#include "backend/ctr_vfs.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <dirent.h>
#include <sys/stat.h>

namespace rd::ctr {
namespace {

std::string to_lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& ch : out) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return out;
}

std::string trim_trailing_slashes(std::string path) {
    while (path.size() > 1 && (path.back() == '/' || path.back() == '\\')) {
        if (path.size() >= 2 && path[path.size() - 2] == ':') break;
        path.pop_back();
    }
    return path;
}

bool split_dos_path(std::string_view rel_path, std::vector<std::string>& parts) {
    parts.clear();
    std::string cur;
    for (char ch : rel_path) {
        if (ch == '\\' || ch == '/') {
            if (!cur.empty()) {
                if (cur == "..") return false;
                if (cur != ".") parts.push_back(std::move(cur));
                cur.clear();
            }
        } else {
            cur.push_back(ch);
        }
    }
    if (!cur.empty()) {
        if (cur == "..") return false;
        if (cur != ".") parts.push_back(std::move(cur));
    }
    return true;
}

std::string join_path(const std::string& base, std::string_view child) {
    if (base.empty()) return std::string(child);
    if (base.back() == '/') return base + std::string(child);
    return base + "/" + std::string(child);
}

bool make_dirs_recursive(const std::string& dir) {
    if (dir.empty()) return false;
    struct stat st{};
    if (stat(dir.c_str(), &st) == 0) return S_ISDIR(st.st_mode);

    std::size_t pos = 0;
    const std::size_t colon = dir.find(":/");
    if (colon != std::string::npos) {
        pos = colon + 2;
    } else if (dir[0] == '/') {
        pos = 1;
    }

    while (pos <= dir.size()) {
        const std::size_t slash = dir.find('/', pos);
        const std::string prefix = (slash == std::string::npos) ? dir : dir.substr(0, slash);
        if (!prefix.empty()) {
            if (mkdir(prefix.c_str(), 0755) != 0 && errno != EEXIST) {
                if (stat(prefix.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
                    return false;
                }
            }
        }
        if (slash == std::string::npos) break;
        pos = slash + 1;
    }
    return true;
}

} // namespace

CtrVfs::CtrVfs(std::string data_root, std::string user_root)
    : data_root_(trim_trailing_slashes(std::move(data_root))),
      user_root_(trim_trailing_slashes(user_root.empty() ? data_root_ : std::move(user_root))) {}

const std::vector<rd::hal::DirEntry>& CtrVfs::cached_dir(const std::string& dir_path) const {
    auto it = dir_cache_.find(dir_path);
    if (it != dir_cache_.end()) return it->second;

    std::vector<rd::hal::DirEntry> entries;
    DIR* dp = opendir(dir_path.c_str());
    if (dp) {
        while (struct dirent* ent = readdir(dp)) {
            const std::string_view name(ent->d_name);
            if (name == "." || name == "..") continue;
            bool is_dir = false;
#ifdef DT_DIR
            if (ent->d_type == DT_DIR) {
                is_dir = true;
            } else if (ent->d_type == DT_UNKNOWN) {
                struct stat st{};
                if (stat(join_path(dir_path, name).c_str(), &st) == 0) {
                    is_dir = S_ISDIR(st.st_mode);
                }
            }
#else
            struct stat st{};
            if (stat(join_path(dir_path, name).c_str(), &st) == 0) {
                is_dir = S_ISDIR(st.st_mode);
            }
#endif
            entries.push_back(rd::hal::DirEntry{std::string(name), is_dir});
        }
        closedir(dp);
    }
    std::sort(entries.begin(), entries.end(),
              [](const rd::hal::DirEntry& a, const rd::hal::DirEntry& b) {
                  return a.name < b.name;
              });
    auto [inserted, _] = dir_cache_.emplace(dir_path, std::move(entries));
    return inserted->second;
}

void CtrVfs::invalidate_dir(const std::string& dir_path) {
    dir_cache_.erase(dir_path);
}

std::string CtrVfs::resolve_path(const std::string& root, std::string_view rel_path) const {
    if (root.empty()) return {};
    std::vector<std::string> parts;
    if (!split_dos_path(rel_path, parts)) return {};
    std::string cur = root;
    for (const auto& part : parts) {
        const auto& entries = cached_dir(cur);
        const std::string needle = to_lower_ascii(part);
        bool matched = false;
        for (const auto& entry : entries) {
            if (to_lower_ascii(entry.name) == needle) {
                cur = join_path(cur, entry.name);
                matched = true;
                break;
            }
        }
        if (!matched) {
            // Fallback direct stat in case FAT32 entry was created externally.
            const std::string direct = join_path(cur, part);
            struct stat st{};
            if (stat(direct.c_str(), &st) != 0) return {};
            cur = direct;
        }
    }
    return cur;
}

bool CtrVfs::exists(std::string_view rel_path) const {
    const std::string resolved = resolve_path(data_root_, rel_path);
    if (resolved.empty()) return false;
    struct stat st{};
    return stat(resolved.c_str(), &st) == 0;
}

bool CtrVfs::file_size(std::string_view rel_path, std::size_t& size) const {
    const std::string resolved = resolve_path(data_root_, rel_path);
    if (resolved.empty()) return false;
    struct stat st{};
    if (stat(resolved.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) return false;
    size = static_cast<std::size_t>(st.st_size);
    return true;
}

bool CtrVfs::read_file(std::string_view rel_path, std::vector<rd::u8>& out) const {
    const std::string resolved = resolve_path(data_root_, rel_path);
    if (resolved.empty()) return false;
    std::FILE* fp = std::fopen(resolved.c_str(), "rb");
    if (!fp) return false;
    if (std::fseek(fp, 0, SEEK_END) != 0) {
        std::fclose(fp);
        return false;
    }
    const long sz = std::ftell(fp);
    if (sz < 0) {
        std::fclose(fp);
        return false;
    }
    if (std::fseek(fp, 0, SEEK_SET) != 0) {
        std::fclose(fp);
        return false;
    }
    out.resize(static_cast<std::size_t>(sz));
    const std::size_t read = (sz > 0) ? std::fread(out.data(), 1, static_cast<std::size_t>(sz), fp) : 0;
    std::fclose(fp);
    return read == static_cast<std::size_t>(sz);
}

bool CtrVfs::write_user_file(std::string_view rel_path, std::span<const rd::u8> data) {
    if (user_root_.empty()) return false;
    std::vector<std::string> parts;
    if (!split_dos_path(rel_path, parts) || parts.empty()) return false;

    std::string target = user_root_;
    for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
        target = join_path(target, parts[i]);
    }
    if (!make_dirs_recursive(target)) return false;

    const std::string full = join_path(target, parts.back());
    const std::string tmp = full + ".tmp";
    std::FILE* fp = std::fopen(tmp.c_str(), "wb");
    if (!fp) return false;
    const std::size_t written =
        data.empty() ? 0 : std::fwrite(data.data(), 1, data.size(), fp);
    const int closed = std::fclose(fp);
    if (closed != 0 || written != data.size()) {
        std::remove(tmp.c_str());
        return false;
    }
    std::remove(full.c_str());
    if (std::rename(tmp.c_str(), full.c_str()) != 0) {
        std::remove(tmp.c_str());
        return false;
    }
    invalidate_dir(target);
    return true;
}

std::vector<std::string> CtrVfs::list_dir(std::string_view rel_dir) const {
    std::vector<std::string> names;
    for (const auto& entry : list_dir_entries(rel_dir)) {
        names.push_back(entry.name);
    }
    return names;
}

std::vector<rd::hal::DirEntry> CtrVfs::list_dir_entries(std::string_view rel_dir) const {
    const std::string resolved = resolve_path(data_root_, rel_dir);
    if (resolved.empty()) return {};
    return cached_dir(resolved);
}

bool CtrVfs::has_required_data() const {
    return exists("MENUBKG.DAT") && exists("N_SYSGFX.PIC") && exists("LEVELS");
}

} // namespace rd::ctr
