#include "backend/ctr_profile.hpp"
#include "backend/ctr_save.hpp"

#include <rd/core/input/menu_reset.h>

#include <algorithm>
#include <cstdio>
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
    return !recover_save(settings_path()).empty();
}

bool CtrProfile::load(rd::Engine& engine) {
    last_error_.clear();
    if (root_.empty()) return false;

    bool loaded_settings = false;
    const std::string btz_path = recover_save(settings_path());
    if (!btz_path.empty()) {
        std::vector<rd::u8> bytes;
        if (read_exact_file(btz_path, rd::formats::kBtzFileSize, bytes) &&
            engine.context().menu.load_settings(bytes)) {
            loaded_settings = true;
        } else {
            last_error_ = "Ignored invalid IGN_WIN.BTZ";
        }
    }

    for (std::size_t i = 0; i < engine.best_trials().size(); ++i) {
        const std::string gpath = recover_save(ghost_path(i));
        if (gpath.empty()) continue;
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
    if (!write_save(settings_path(), bytes)) {
        last_error_ = "Failed to save IGN_WIN.BTZ";
        return false;
    }

    last_saved_settings_ = bytes;
    ++save_count_;
    if (reset_ghosts) {
        for (auto idx : engine.context().menu.ghost_reset_order) {
            const std::string gpath = ghost_path(idx);
            if (!gpath.empty() && !erase_save(gpath)) {
                last_error_ = "Failed to remove ghost during reset";
            }
        }
    }

    return last_error_.empty();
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
    if (!write_save(ghost_path(static_cast<std::size_t>(best.track)), bytes)) {
        last_error_ = "Failed to save ghost";
        return false;
    }

    ++ghost_save_count_;
    return true;
}

bool CtrProfile::verify_saved_settings() const {
    if (save_count_ == 0) return false;
    std::vector<rd::u8> bytes;
    if (!read_exact_file(settings_path(), rd::formats::kBtzFileSize, bytes)) return false;
    rd::MenuState decoded;
    return std::ranges::equal(bytes, last_saved_settings_) && decoded.load_settings(bytes);
}

} // namespace rd::ctr
