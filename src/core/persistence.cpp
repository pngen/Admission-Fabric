#include "admission_fabric/persistence.hpp"

#include <algorithm>
#include <atomic>
#include <fstream>
#include <string>
#include <utility>

#ifdef _WIN32
    #include <windows.h>
#else
    #include <fcntl.h>
    #include <unistd.h>
#endif

namespace admission_fabric {

namespace {

Status write_file(const std::filesystem::path& path, const std::vector<std::uint8_t>& data) {
    {
        std::ofstream os(path, std::ios::binary | std::ios::trunc);
        if (!os) return Status::failure(ErrorCode::PersistenceIoError, "cannot open temp file");
        os.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
        os.close();
        if (!os) return Status::failure(ErrorCode::PersistenceIoError, "write failed");
    }
    // The bytes are on the disk before the name points to them.
#ifdef _WIN32
    HANDLE h = ::CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    const bool flushed = h != INVALID_HANDLE_VALUE && ::FlushFileBuffers(h);
    if (h != INVALID_HANDLE_VALUE) ::CloseHandle(h);
#else
    const int fd = ::open(path.c_str(), O_WRONLY);
    const bool flushed = fd >= 0 && ::fsync(fd) == 0;
    if (fd >= 0) ::close(fd);
#endif
    return flushed ? Status::success() : Status::failure(ErrorCode::PersistenceIoError, "flush failed");
}

#ifdef _WIN32
// Someone reading the file, or replacing it, is in the way for a moment only.
bool busy(DWORD error) { return error == ERROR_ACCESS_DENIED || error == ERROR_SHARING_VIOLATION; }
constexpr int kBusyTries = 100;
#endif

bool replace_file(const std::filesystem::path& from, const std::filesystem::path& to) {
#ifdef _WIN32
    for (int i = 0;; ++i) {
        if (::MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
        if (!busy(::GetLastError()) || i >= kBusyTries) return false;
        ::Sleep(10);
    }
#else
    std::error_code ec;
    std::filesystem::rename(from, to, ec);
    return !ec;
#endif
}

bool read_file(const std::filesystem::path& path, std::vector<std::uint8_t>& out) {
#ifdef _WIN32
    HANDLE h = INVALID_HANDLE_VALUE;
    for (int i = 0;; ++i) {
        h = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                          OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) break;
        if (!busy(::GetLastError()) || i >= kBusyTries) return false;
        ::Sleep(10);
    }
    LARGE_INTEGER size{};
    bool ok = ::GetFileSizeEx(h, &size) && size.QuadPart <= 0xFFFFFFFFLL;
    if (ok) out.resize(static_cast<std::size_t>(size.QuadPart));
    for (std::size_t at = 0; ok && at < out.size();) {
        DWORD got = 0;
        ok = ::ReadFile(h, out.data() + at, static_cast<DWORD>((std::min)(out.size() - at, std::size_t{1} << 26)), &got, nullptr) && got > 0;
        at += got;
    }
    ::CloseHandle(h);
    return ok;
#else
    std::ifstream is(path, std::ios::binary);
    if (!is) return false;
    out.assign(std::istreambuf_iterator<char>(is), std::istreambuf_iterator<char>());
    return !is.bad();
#endif
}

} // namespace

Status StateStore::build_payload(const AdmissionFabric& f, std::vector<std::uint8_t>& out, const PersistenceConfig& cfg) const {
    ByteWriter w;
    Status s = f.save_state(w);
    if (!s.ok()) return s;
    out = ByteWriter::frame(cfg.magic, cfg.version, w.data());
    return Status::success();
}

Status StateStore::apply_payload(AdmissionFabric& f, const std::vector<std::uint8_t>& payload, const PersistenceConfig& cfg) const {
    std::vector<std::uint8_t> body;
    std::string err;
    // A framed buffer ends with a 16-byte trailer; split and validate.
    if (!ByteReader::parse_frame(payload, cfg.magic, cfg.version, body, err))
        return Status::failure(ErrorCode::PersistenceChecksumMismatch, err);
    ByteReader r(body);
    AdmissionFabric next = f;   // `f` changes only when everything is valid
    Status s = next.restore_state(r);
    if (!s.ok()) return s;
    if (!r.ok()) return Status::failure(ErrorCode::PersistenceCorrupt, r.error());
    if (r.remaining() != 0) return Status::failure(ErrorCode::PersistenceCorrupt, "trailing bytes after state");
    f = std::move(next);
    return Status::success();
}

Status StateStore::save(const PersistenceConfig& cfg, const AdmissionFabric& f) const {
    std::vector<std::uint8_t> payload;
    Status s = build_payload(f, payload, cfg);
    if (!s.ok()) return s;

    // Build the destination directory if missing.
    if (auto parent = cfg.path.parent_path(); !parent.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(parent, ec);
    }

    // 1. Write the temporary file. Every save has its own.
#ifdef _WIN32
    const unsigned long pid = ::GetCurrentProcessId();
#else
    const long pid = static_cast<long>(::getpid());
#endif
    static std::atomic<std::uint64_t> saves{0};
    std::filesystem::path tmp = cfg.temp_path();
    tmp += "." + std::to_string(pid) + "." + std::to_string(++saves);
    Status written = write_file(tmp, payload);

    // 2. Atomic replace.
    if (written.ok() && !replace_file(tmp, cfg.path)) written = Status::failure(ErrorCode::PersistenceIoError, "atomic rename failed");
    if (!written.ok()) {
        std::error_code ec;
        std::filesystem::remove(tmp, ec);
    }
    return written;
}

Result<std::vector<std::uint8_t>> StateStore::load_payload(const PersistenceConfig& cfg) const {
    std::vector<std::uint8_t> bytes;
    if (!read_file(cfg.path, bytes))
        return Result<std::vector<std::uint8_t>>::fail(ErrorCode::PersistenceIoError, "cannot read state file");
    if (bytes.empty()) return Result<std::vector<std::uint8_t>>::fail(ErrorCode::PersistenceTruncated, "empty state file");
    std::vector<std::uint8_t> body;
    std::string err;
    if (!ByteReader::parse_frame(bytes, cfg.magic, cfg.version, body, err))
        return Result<std::vector<std::uint8_t>>::fail(ErrorCode::PersistenceChecksumMismatch, err);
    return Result<std::vector<std::uint8_t>>::ok(std::move(bytes));
}

Status StateStore::load(const PersistenceConfig& cfg, AdmissionFabric& f) const {
    auto r = load_payload(cfg);
    if (!r.has_value()) return Status::failure(r.code(), r.message());
    return apply_payload(f, r.value(), cfg);
}

std::size_t StateStore::payload_size(const AdmissionFabric& f, const PersistenceConfig& cfg) {
    StateStore st;
    std::vector<std::uint8_t> payload;
    if (!st.build_payload(f, payload, cfg).ok()) return 0;
    return payload.size();
}

} // namespace admission_fabric
