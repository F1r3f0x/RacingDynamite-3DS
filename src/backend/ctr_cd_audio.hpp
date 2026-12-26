#ifndef RD_CTR_CD_AUDIO_HPP
#define RD_CTR_CD_AUDIO_HPP

#include <rd/core/hal/audio.hpp>
#include <rd/core/types.hpp>

#include <memory>
#include <span>
#include <string>
#include <vector>

namespace rd::ctr {

class CtrCdAudio final : public rd::hal::ICdAudio {
  public:
    explicit CtrCdAudio(std::string music_dir = "sdmc:/3ds/RacingDynamite/music");
    ~CtrCdAudio() override;

    CtrCdAudio(const CtrCdAudio&) = delete;
    CtrCdAudio& operator=(const CtrCdAudio&) = delete;

    // Attach to a dedicated ndsp hardware channel with a Core 1 streaming thread.
    // Must be called after ndspInit() (CtrAudio::open) and detached before ndspExit().
    bool attach_ndsp_channel(int channel = 1);
    void detach_ndsp();
    void set_suspended(bool suspended);
    bool hw_streaming() const noexcept;
    int hw_thread_core() const noexcept;
    rd::u32 hw_underruns() const noexcept;
    double hw_decode_ms() const noexcept;

    bool probe_media() override;
    bool media_present() const noexcept override { return media_present_; }
    rd::i32 track_count() const noexcept override { return static_cast<rd::i32>(tracks_.size()); }
    rd::i32 total_length_frames() const noexcept override { return leadout_frame_; }
    bool query_track(rd::i32 track_index_1based, rd::hal::CdTrackInfo& out) const noexcept override;
    rd::i32 current_frame() const noexcept override;
    rd::i32 current_track() const noexcept override;
    bool is_playing() const noexcept override;
    bool set_audio_enabled(bool enabled) override;
    void set_user_muted(bool muted);
    bool user_muted() const noexcept;
    bool seek_frame(rd::i32 frame) override;
    bool play_range(rd::i32 first, rd::i32 last_inclusive) override;
    bool resume() override;
    void mix_into(std::span<rd::i16> stereo, rd::u32 rate) override;
    void stop() override;
    bool close() override;

    rd::i32 audio_track_count() const noexcept {
        return tracks_.size() > 1 ? static_cast<rd::i32>(tracks_.size() - 1) : 0;
    }
    rd::u64 mixed_music_frames() const noexcept;
    bool has_nonzero_output() const noexcept;

  private:
    struct TrackEntry {
        std::string path;
        bool is_ogg = false;
        rd::i32 sample_rate = 0;
        rd::i32 channels = 0;
        rd::i64 total_pcm = 0;
        rd::i64 data_offset = 0; // WAV PCM byte offset
    };
    struct Stream;
    struct HwStream;

    bool select_track_unlocked(rd::i32 track, std::unique_ptr<Stream>& slot) const;
    void hw_thread_loop();

    std::string music_dir_;
    bool probed_ = false;
    bool media_present_ = false;
    bool playing_ = false;
    bool audio_enabled_ = true;
    bool user_muted_ = false;
    rd::i32 leadout_frame_ = 0;
    rd::i32 current_frame_ = 0;
    rd::i32 current_track_ = 0;
    rd::i64 sample_ = 0;
    rd::i64 end_sample_ = 0;
    rd::u32 phase_ = 0;
    rd::u32 rate_ = 0;
    rd::u64 mixed_music_frames_ = 0;
    bool nonzero_output_ = false;

    std::vector<rd::hal::CdTrackInfo> tracks_;
    std::vector<TrackEntry> entries_;
    std::unique_ptr<Stream> stream_;
    std::unique_ptr<HwStream> hw_;
};

} // namespace rd::ctr

#endif // RD_CTR_CD_AUDIO_HPP
