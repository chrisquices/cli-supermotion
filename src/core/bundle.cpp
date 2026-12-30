#include "bundle.hpp"
#include <CommonCrypto/CommonDigest.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <mach-o/utils.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <pwd.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdlib>
#include <exception>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

namespace fs = std::filesystem;
using std::runtime_error;
using std::string;

namespace {
struct Asset {
    const char *name;
    size_t offset, size;
    mode_t mode;
    const char *sha256;
};

// Generated from the exact files stored in the signed __SUPERMOTION section.
#include "assets.inc"

struct File {
    int fd;
    explicit File(int descriptor) : fd(descriptor) {}
    ~File() { if (fd >= 0) close(fd); }
    File(const File &) = delete;
    File &operator=(const File &) = delete;
};

[[noreturn]] void ioError(const fs::path &path) {
    throw std::system_error(errno, std::generic_category(), path.string());
}

fs::path cacheRoot() {
    const char *home = getenv("HOME");
    if (!home || !*home) {
        const auto *user = getpwuid(getuid());
        home = user ? user->pw_dir : nullptr;
    }
    if (!home || home[0] != '/') throw runtime_error("A writable user home directory is required.");
    auto cache = fs::path(home) / "Library/Caches";
    fs::create_directories(cache);
    return cache / "supermotion";
}

void privateDirectory(const fs::path &path) {
    if (mkdir(path.c_str(), 0700) && errno != EEXIST) ioError(path);
    struct stat st{};
    if (lstat(path.c_str(), &st)) ioError(path);
    if (!S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 0077))
        throw runtime_error("The SuperMotion cache must be a private directory owned by this user.");
}

bool valid(const void *bytes, const Asset &asset) {
    std::array<unsigned char, CC_SHA256_DIGEST_LENGTH> hash{};
    if (asset.size > UINT32_MAX || !CC_SHA256(bytes, CC_LONG(asset.size), hash.data())) return false;
    constexpr char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < hash.size(); ++i) {
        if (asset.sha256[2*i] != hex[hash[i] >> 4] || asset.sha256[2*i+1] != hex[hash[i] & 15])
            return false;
    }
    return true;
}

bool cached(const fs::path &path, const Asset &asset) {
    File file(open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK));
    if (file.fd < 0) {
        if (errno == ENOENT) return false;
        ioError(path);
    }
    struct stat st{};
    if (fstat(file.fd, &st)) ioError(path);
    if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() || st.st_nlink != 1)
        throw runtime_error("Unsafe file in the SuperMotion cache. Check its ownership and links.");
    if (size_t(st.st_size) != asset.size || (st.st_mode & 07777) != asset.mode) return false;
    void *bytes = mmap(nullptr, asset.size, PROT_READ, MAP_PRIVATE, file.fd, 0);
    if (bytes == MAP_FAILED) ioError(path);
    bool intact = valid(bytes, asset);
    munmap(bytes, asset.size);
    return intact;
}

void publish(const fs::path &path, const Asset &asset, const uint8_t *bytes) {
    if (!valid(bytes, asset)) throw runtime_error("Damaged embedded file. Replace the SuperMotion executable.");
    auto temp = (path.parent_path() / ".unpack-XXXXXX").string();
    File out(mkstemp(temp.data()));
    if (out.fd < 0) ioError(path);
    try {
        size_t pos = 0;
        while (pos < asset.size) {
            ssize_t n = write(out.fd, bytes + pos, asset.size - pos);
            if (n == -1 && errno == EINTR) continue;
            if (n <= 0) ioError(path);
            pos += size_t(n);
        }
        if (fchmod(out.fd, asset.mode)) ioError(path);
        int result = close(out.fd);
        out.fd = -1;
        if (result || rename(temp.c_str(), path.c_str())) ioError(path);
    } catch (...) {
        unlink(temp.c_str());
        throw;
    }
}

void unpack(const fs::path &root, const std::vector<const Asset *> &needed) {
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::vector<char> executable(size);
    if (_NSGetExecutablePath(executable.data(), &size)) throw runtime_error("Cannot locate the executable.");

    // macOS maps the universal file just for the duration of this callback.
    // Keep the large section out of the arm64 dyld shared-cache address range.
    // Both launchers read the same signed section from the x86_64 slice.
    __block bool found = false;
    __block std::exception_ptr failure;
    int result = macho_for_each_slice(executable.data(), ^(const mach_header *slice, uint64_t, size_t length, bool *stop) {
        if (slice->cputype != CPU_TYPE_X86_64 || slice->magic != MH_MAGIC_64) return;
        *stop = true;
        // This is a file mapping. Zero-filled segments occupy virtual memory
        // but no bytes on disk, so only the section's file offset is valid.
        const auto *section = getsectbynamefromheader_64(
            reinterpret_cast<const mach_header_64 *>(slice), "__SUPERMOTION", "__assets");
        if (!section || section->size != payloadSize || section->offset > length ||
            section->size > length - section->offset) return;
        const auto *data = reinterpret_cast<const uint8_t *>(slice) + section->offset;
        const auto bytes = section->size;
        found = true;
        try {
            for (const Asset *asset : needed) {
                if (asset->offset > bytes || asset->size > bytes - asset->offset)
                    throw runtime_error("Invalid embedded file range.");
                publish(root / asset->name, *asset, data + asset->offset);
            }
        } catch (...) {
            failure = std::current_exception();
        }
    });
    if (failure) std::rethrow_exception(failure);
    if (result || !found) throw runtime_error("Missing or damaged embedded resources. Copy the complete executable again.");
}
} // namespace

fs::path runtimeRoot() {
    const auto base = cacheRoot();
    const auto root = base / bundleID;
    privateDirectory(base);
    privateDirectory(root);
    File lock(open(root.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_DIRECTORY));
    if (lock.fd < 0 || flock(lock.fd, LOCK_EX)) ioError(root);
    for (const auto *dir : {"runtime", "runtime/bin", "runtime/Frameworks", "models", ".state", ".state/tmp"})
        privateDirectory(root / dir);

    std::vector<const Asset *> needed;
    for (const auto &asset : resources)
        if (!cached(root / asset.name, asset)) needed.push_back(&asset);
    if (!needed.empty()) unpack(root, needed);
    return root;
}
