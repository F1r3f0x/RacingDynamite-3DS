#ifndef RD_CTR_PROFILE_HPP
#define RD_CTR_PROFILE_HPP

#include <rd/core/engine.hpp>
#include <rd/core/formats/persistence_formats.hpp>
#include <rd/core/types.hpp>

#include <string>

namespace rd::ctr {

class CtrProfile {
  public:
    explicit CtrProfile(std::string root = "sdmc:/3ds/RacingDynamite/profile");

    bool has_settings() const;
    bool load(rd::Engine& engine);
    bool store(rd::Engine& engine, bool reset_ghosts = false);
    bool save_trial(const rd::formats::GstGhost& best);
    bool verify_saved_settings() const;

    rd::u32 save_count() const noexcept { return save_count_; }
    rd::u32 ghost_save_count() const noexcept { return ghost_save_count_; }
    const std::string& root() const noexcept { return root_; }
    const std::string& last_error() const noexcept { return last_error_; }

  private:
    std::string settings_path() const;
    std::string ghosts_dir() const;
    std::string ghost_path(std::size_t track_index) const;

    std::string root_;
    rd::MenuState::SettingsImage last_saved_settings_{};
    rd::u32 save_count_ = 0;
    rd::u32 ghost_save_count_ = 0;
    std::string last_error_;
};

} // namespace rd::ctr

#endif // RD_CTR_PROFILE_HPP
