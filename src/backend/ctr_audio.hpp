#ifndef RD_CTR_AUDIO_HPP
#define RD_CTR_AUDIO_HPP

#include <rd/core/hal/audio.hpp>
#include <rd/core/types.hpp>

#include <memory>
#include <span>

namespace rd::ctr {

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
