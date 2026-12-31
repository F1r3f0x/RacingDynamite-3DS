#ifndef RD_CTR_AUDIO_HPP
#define RD_CTR_AUDIO_HPP

#include <rd/core/hal/audio.hpp>
#include <rd/core/types.hpp>

#include <memory>
#include <span>

namespace rd::ctr {

enum class AudioBufState : rd::u8 {
    free = 0,
    queued = 1,
    playing = 2,
    done = 3,
};

constexpr std::size_t next_audio_slot_after_discard(std::span<const AudioBufState> states,
                                                    std::size_t start) noexcept {
    const std::size_t n = states.size();
    if (n == 0u) return 0u;
    const std::size_t base = start % n;
    std::size_t oldest_queued = n;
    for (std::size_t i = 0; i < n; ++i) {
        const std::size_t idx = (base + i) % n;
        if (states[idx] == AudioBufState::playing) {
            return (idx + 1u) % n;
        }
        if (oldest_queued == n && states[idx] == AudioBufState::queued) {
            oldest_queued = idx;
        }
    }
    if (oldest_queued < n) return (oldest_queued + 1u) % n;
    return (base + 1u) % n;
}

class CtrAudio final : public rd::hal::IAudioOutput {
  public:
    CtrAudio();
    ~CtrAudio() override;

    CtrAudio(const CtrAudio&) = delete;
    CtrAudio& operator=(const CtrAudio&) = delete;

    bool open(rd::u32 sample_rate);
    void close();

    bool available() const noexcept;
    rd::u32 sample_rate() const noexcept override;
    rd::u64 mixed_frames() const noexcept;
    rd::u32 dropped_frames() const noexcept;
    std::size_t queued_blocks() const noexcept;

    void advance_clock(rd::Engine& engine);
    void reset_clock() noexcept;
    void fill_audio(rd::Engine& engine) override;
    void fill_audio_budgeted(rd::Engine& engine, std::size_t target_bufs, std::size_t max_blocks);
    void submit_pcm_s16(std::span<const rd::i16> interleaved_stereo) override;
    void discard_queued_audio() override;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace rd::ctr

#endif // RD_CTR_AUDIO_HPP
