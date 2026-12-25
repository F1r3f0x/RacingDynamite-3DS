#include "backend/ctr_profile.hpp"

#include <rd/core/input/menu_reset.h>

#include <cerrno>
#include <cstdio>
#include <sys/stat.h>
#include <vector>

namespace rd::ctr {
namespace {

std::string trim_trailing_slashes(std::string path) {
    while (path.size() > 1 && (path.back() == '/' || path.back() == '\\')) {
        if (path.size() >= 2 && path[path.size() - 2] == ':') break;
        path.pop_back();
    }
    return path;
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

bool read_exact_file(const std::string& path, std::size_t expected_size, std::vector<rd::u8>& out) {
    std::FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) return false;

    if (std::fseek(fp, 0, SEEK_END) != 0) {
        std::fclose(fp);
        return false;
    }
    const long sz = std::ftell(fp);
    if (sz < 0 || static_cast<std::size_t>(sz) != expected_size) {
        std::fclose(fp);
        return false;
    }
    if (std::fseek(fp, 0, SEEK_SET) != 0) {
        std::fclose(fp);
        return false;
    }

    out.resize(expected_size);
    const std::size_t got = std::fread(out.data(), 1, expected_size, fp);
    std::fclose(fp);
    return got == expected_size;
}

bool atomic_write_file(const std::string& parent_dir, const std::string& dst,
                       std::span<const rd::u8> bytes) {
    if (!make_dirs_recursive(parent_dir)) return false;

    const std::string tmp = dst + ".tmp";
    std::FILE* fp = std::fopen(tmp.c_str(), "wb");
    if (!fp) return false;

    const std::size_t written =
        bytes.empty() ? 0 : std::fwrite(bytes.data(), 1, bytes.size(), fp);
    const int closed = std::fclose(fp);
    if (closed != 0 || written != bytes.size()) {
        std::remove(tmp.c_str());
        return false;
    }

    std::remove(dst.c_str());
    if (std::rename(tmp.c_str(), dst.c_str()) != 0) {
        std::remove(tmp.c_str());
        return false;
    }
    return true;
}

} // namespace

CtrProfile::CtrProfile(std::string root) : root_(trim_trailing_slashes(std::move(root))) {}

std::string CtrProfile::settings_path() const {
    return root_.empty() ? std::string{} : (root_ + "/IGN_WIN.BTZ");
}

std::string CtrProfile::ghosts_dir() const {
    return root_.empty() ? std::string{} : (root_ + "/GHOSTS");
}

std::string CtrProfile::ghost_path(std::size_t track_index) const {
    const char* name = rd_ghost_filename(track_index);
    if (root_.empty() || !name) return {};
    return ghosts_dir() + "/" + name;
}

bool CtrProfile::has_settings() const {
    if (root_.empty()) return false;
    struct stat st{};
    return stat(settings_path().c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

bool CtrProfile::load(rd::Engine& engine) {
    last_error_.clear();
    if (root_.empty()) return false;

    bool loaded_settings = false;
    const std::string btz_path = settings_path();
    struct stat st{};
    if (stat(btz_path.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
        std::vector<rd::u8> bytes;
        if (read_exact_file(btz_path, rd::formats::kBtzFileSize, bytes) &&
            engine.context().menu.load_settings(bytes)) {
            loaded_settings = true;
        } else {
            last_error_ = "Ignored invalid IGN_WIN.BTZ";
        }
    }

    for (std::size_t i = 0; i < engine.best_trials().size(); ++i) {
        const std::string gpath = ghost_path(i);
        if (gpath.empty()) continue;
        if (stat(gpath.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
        std::vector<rd::u8> bytes;
        if (!read_exact_file(gpath, rd::formats::kGstFileSize, bytes) ||
            !engine.import_best(i, bytes)) {
            last_error_ = "Ignored invalid ghost file";
        }
    }

    return loaded_settings;
}

bool CtrProfile::store(rd::Engine& engine, bool reset_ghosts) {
    last_error_.clear();
    if (root_.empty()) return false;

    const auto bytes = engine.context().menu.export_settings();
    if (!atomic_write_file(root_, settings_path(), bytes)) {
        last_error_ = "Failed to save IGN_WIN.BTZ";
        return false;
    }

    if (reset_ghosts) {
        for (auto idx : engine.context().menu.ghost_reset_order) {
            const std::string gpath = ghost_path(idx);
            if (!gpath.empty()) {
                if (std::remove(gpath.c_str()) != 0 && errno != ENOENT) {
                    last_error_ = "Failed to remove ghost during reset";
                }
            }
        }
    }

    ++save_count_;
    return true;
}

bool CtrProfile::save_trial(const rd::formats::GstGhost& best) {
    last_error_.clear();
    if (root_.empty()) return false;
    if (best.track < 0 || best.track >= 7 ||
        best.records.size() != rd::formats::kGstRecordCount) {
        last_error_ = "Invalid time trial ghost";
        return false;
    }

    const auto bytes = rd::formats::save_gst_ghost(best);
    if (!atomic_write_file(ghosts_dir(), ghost_path(static_cast<std::size_t>(best.track)), bytes)) {
        last_error_ = "Failed to save ghost";
        return false;
    }

    ++ghost_save_count_;
    return true;
}

bool CtrProfile::verify_saved_settings() const {
    if (root_.empty()) return false;
    std::vector<rd::u8> bytes;
    if (!read_exact_file(settings_path(), rd::formats::kBtzFileSize, bytes)) return false;
    rd::formats::BtzSettings decoded{};
    return rd::formats::load_btz_settings(bytes, decoded);
}

} // namespace rd::ctr
