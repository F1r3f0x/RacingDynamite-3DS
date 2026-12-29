#include "backend/ctr_save.hpp"

#include <cerrno>
#include <cstdio>
#include <sys/stat.h>
#include <unistd.h>

namespace rd::ctr {
namespace {

bool make_parent_dirs(const std::string& path) {
    std::size_t pos = path.find(":/");
    pos = pos == std::string::npos ? 0 : pos + 2;
    while ((pos = path.find('/', pos)) != std::string::npos) {
        const std::string parent = path.substr(0, pos++);
        if (parent.empty()) continue;
        struct stat st{};
        if (stat(parent.c_str(), &st) == 0) {
            if (!S_ISDIR(st.st_mode)) return false;
        } else if (errno != ENOENT || mkdir(parent.c_str(), 0755) != 0) {
            return false;
        }
    }
    return true;
}

bool unlink_if_present(const std::string& path) {
    return unlink(path.c_str()) == 0 || errno == ENOENT;
}

} // namespace

std::string recover_save(const std::string& path) {
    if (path.empty()) return {};
    struct stat st{};
    if (stat(path.c_str(), &st) == 0) return S_ISREG(st.st_mode) ? path : std::string{};
    if (errno != ENOENT) return {};
    const std::string backup = path + ".bak";
    if (stat(backup.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return {};
    // A read-only card can still load the backup even when it cannot rename it.
    return std::rename(backup.c_str(), path.c_str()) == 0 ? path : backup;
}

bool promote_save(const std::string& path) {
    if (path.empty()) return false;
    const std::string tmp = path + ".tmp";
    const std::string backup = path + ".bak";
    struct stat st{};
    if (stat(tmp.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return false;

    // FAT can reject renaming onto an existing file. Keep the previous save
    // recoverable throughout the gap between the two renames.
    if (stat(path.c_str(), &st) == 0) {
        if (!S_ISREG(st.st_mode) || !unlink_if_present(backup) ||
            std::rename(path.c_str(), backup.c_str()) != 0) {
            unlink(tmp.c_str());
            return false;
        }
    } else if (errno != ENOENT) {
        unlink(tmp.c_str());
        return false;
    }
    if (std::rename(tmp.c_str(), path.c_str()) != 0) {
        // A failed rollback leaves .bak available for the next read.
        recover_save(path);
        unlink(tmp.c_str());
        return false;
    }
    unlink_if_present(backup);
    return true;
}

bool write_save(const std::string& path, std::span<const std::uint8_t> bytes) {
    if (path.empty()) return false;
    const std::string tmp = path + ".tmp";
    std::FILE* fp = std::fopen(tmp.c_str(), "wb");
    if (!fp && errno == ENOENT && make_parent_dirs(path)) {
        fp = std::fopen(tmp.c_str(), "wb");
    }
    if (!fp) return false;
    const bool written = bytes.empty() || std::fwrite(bytes.data(), 1, bytes.size(), fp) == bytes.size();
    const bool ok = written && !std::ferror(fp);
    if (std::fclose(fp) != 0 || !ok) {
        unlink(tmp.c_str());
        return false;
    }
    return promote_save(path);
}

bool erase_save(const std::string& path) {
    // A deliberately reset ghost must never be revived from a stale backup.
    return !path.empty() && unlink_if_present(path + ".bak") &&
           unlink_if_present(path + ".tmp") && unlink_if_present(path);
}

} // namespace rd::ctr
