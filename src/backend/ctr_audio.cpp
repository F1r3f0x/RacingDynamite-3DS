#include "backend/ctr_audio.hpp"

#include <rd/core/engine.hpp>

#include <3ds.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>

namespace rd::ctr {

namespace {
constexpr int kChannel = 0;
constexpr std::size_t kRingBufCount = 6;
constexpr std::size_t kTargetQueuedBufs = 3; // ~69.6 ms cushion, ~46 ms menu click latency
} // namespace

struct CtrAudio::Impl {
    bool available = false;
    rd::u32 sample_rate = 22050u;
    rd::u32 frames_per_buf = 512u;
    std::size_t next_buf = 0;
    rd::u64 mixed_frames = 0;
    rd::i16* pcm_slab = nullptr;
    std::array<ndspWaveBuf, kRingBufCount> wave_bufs{};
};

CtrAudio::CtrAudio() : impl_(std::make_unique<Impl>()) {}

CtrAudio::~CtrAudio() {
    close();
}

bool CtrAudio::open(rd::u32 sample_rate) {
    close();
    if (!impl_) impl_ = std::make_unique<Impl>();

    if (sample_rate >= 44100u) {
        impl_->sample_rate = 44100u;
        impl_->frames_per_buf = 1024u; // ~23.2 ms/buf, 6 bufs = 24 KiB LinRAM
    } else {
        impl_->sample_rate = 22050u;
        impl_->frames_per_buf = 512u;  // ~23.2 ms/buf, 6 bufs = 12 KiB LinRAM
    }

    // Missing sdmc:/3ds/dspfirm.cdc causes ndspInit() to fail gracefully on real 3DS.
    if (R_FAILED(ndspInit())) {
        impl_->available = false;
        return false;
    }

    const std::size_t samples_per_buf = static_cast<std::size_t>(impl_->frames_per_buf) * 2u;
    const std::size_t total_bytes = kRingBufCount * samples_per_buf * sizeof(rd::i16);
    impl_->pcm_slab = static_cast<rd::i16*>(linearAlloc(total_bytes));
    if (!impl_->pcm_slab) {
        ndspExit();
        impl_->available = false;
        return false;
    }

    std::memset(impl_->pcm_slab, 0, total_bytes);
    std::memset(impl_->wave_bufs.data(), 0, sizeof(impl_->wave_bufs));
    for (std::size_t i = 0; i < kRingBufCount; ++i) {
        auto& wb = impl_->wave_bufs[i];
        wb.data_pcm16 = impl_->pcm_slab + i * samples_per_buf;
        wb.nsamples = impl_->frames_per_buf;
        wb.looping = false;
        wb.status = NDSP_WBUF_FREE;
    }

    ndspSetOutputMode(NDSP_OUTPUT_STEREO);
    ndspSetClippingMode(NDSP_CLIP_SOFT);
    ndspChnReset(kChannel);
    ndspChnInitParams(kChannel);
    ndspChnSetInterp(kChannel, NDSP_INTERP_POLYPHASE);
    ndspChnSetRate(kChannel, static_cast<float>(impl_->sample_rate));
    ndspChnSetFormat(kChannel, NDSP_FORMAT_STEREO_PCM16);

    float mix[12]{};
    // Leave clean headroom alongside Music Channel 1 (0.55f) under NDSP_CLIP_SOFT.
    mix[0] = 0.75f;
    mix[1] = 0.75f;
    ndspChnSetMix(kChannel, mix);

    impl_->next_buf = 0;
    impl_->mixed_frames = 0;
    impl_->available = true;
    return true;
}

void CtrAudio::close() {
    if (!impl_) return;
    if (impl_->available) {
        ndspChnWaveBufClear(kChannel);
        ndspChnReset(kChannel);
        ndspExit();
        impl_->available = false;
    }
    if (impl_->pcm_slab) {
        linearFree(impl_->pcm_slab);
        impl_->pcm_slab = nullptr;
    }
    std::memset(impl_->wave_bufs.data(), 0, sizeof(impl_->wave_bufs));
    impl_->next_buf = 0;
}

bool CtrAudio::available() const noexcept {
    return impl_ && impl_->available;
}

rd::u32 CtrAudio::sample_rate() const noexcept {
    return impl_ ? impl_->sample_rate : 22050u;
}

rd::u64 CtrAudio::mixed_frames() const noexcept {
    return impl_ ? impl_->mixed_frames : 0u;
}

rd::u32 CtrAudio::dropped_frames() const noexcept {
    return available() ? static_cast<rd::u32>(ndspGetDroppedFrames()) : 0u;
}

std::size_t CtrAudio::queued_blocks() const noexcept {
    if (!available()) return 0u;
    std::size_t queued = 0u;
    for (const auto& wb : impl_->wave_bufs) {
        if (wb.status == NDSP_WBUF_QUEUED || wb.status == NDSP_WBUF_PLAYING) {
            ++queued;
        }
    }
    return queued;
}

void CtrAudio::reset_clock() noexcept {
    // engine.mix_audio() drives rd_core's mixer clock directly.
}

void CtrAudio::advance_clock(rd::Engine&) {
    // engine.mix_audio() drives rd_core's mixer clock directly.
}

void CtrAudio::fill_audio(rd::Engine& engine) {
    fill_audio_budgeted(engine, kTargetQueuedBufs, kRingBufCount);
}

void CtrAudio::fill_audio_budgeted(rd::Engine& engine, std::size_t target_bufs,
                                   std::size_t max_blocks) {
    if (!available() || max_blocks == 0u) return;

    const std::size_t cap = std::min(target_bufs, kRingBufCount);
    std::size_t queued = queued_blocks();
    std::size_t mixed = 0u;

    const std::size_t samples_per_buf = static_cast<std::size_t>(impl_->frames_per_buf) * 2u;
    const std::size_t byte_size = samples_per_buf * sizeof(rd::i16);

    while (queued < cap && mixed < max_blocks) {
        auto& buf = impl_->wave_bufs[impl_->next_buf];
        if (buf.status != NDSP_WBUF_FREE && buf.status != NDSP_WBUF_DONE) {
            break;
        }

        engine.mix_audio(std::span<rd::i16>(buf.data_pcm16, samples_per_buf));
        buf.nsamples = impl_->frames_per_buf;
        buf.adpcm_data = nullptr;
        buf.offset = 0;
        buf.looping = false;
        buf.status = NDSP_WBUF_FREE;
        buf.sequence_id = 0;
        buf.next = nullptr;
        DSP_FlushDataCache(buf.data_pcm16, static_cast<::u32>(byte_size));
        ndspChnWaveBufAdd(kChannel, &buf);

        impl_->mixed_frames += impl_->frames_per_buf;
        impl_->next_buf = (impl_->next_buf + 1u) % kRingBufCount;
        ++queued;
        ++mixed;
    }
}

void CtrAudio::submit_pcm_s16(std::span<const rd::i16> interleaved_stereo) {
    if (!available() || interleaved_stereo.size() < 2u) return;

    auto& buf = impl_->wave_bufs[impl_->next_buf];
    if (buf.status != NDSP_WBUF_FREE && buf.status != NDSP_WBUF_DONE) {
        return;
    }

    const rd::u32 frames = static_cast<rd::u32>(
        std::min<std::size_t>(interleaved_stereo.size() / 2u, impl_->frames_per_buf));
    if (frames == 0u) return;

    const std::size_t byte_size = static_cast<std::size_t>(frames) * 2u * sizeof(rd::i16);
    std::memcpy(buf.data_pcm16, interleaved_stereo.data(), byte_size);
    buf.nsamples = frames;
    buf.adpcm_data = nullptr;
    buf.offset = 0;
    buf.looping = false;
    buf.status = NDSP_WBUF_FREE;
    buf.sequence_id = 0;
    buf.next = nullptr;
    DSP_FlushDataCache(buf.data_pcm16, static_cast<::u32>(byte_size));
    ndspChnWaveBufAdd(kChannel, &buf);

    impl_->mixed_frames += frames;
    impl_->next_buf = (impl_->next_buf + 1u) % kRingBufCount;
}

void CtrAudio::discard_queued_audio() {
    if (!available()) return;

    std::array<AudioBufState, kRingBufCount> states{};
    for (std::size_t i = 0; i < kRingBufCount; ++i) {
        switch (impl_->wave_bufs[i].status) {
        case NDSP_WBUF_QUEUED:
            states[i] = AudioBufState::queued;
            break;
        case NDSP_WBUF_PLAYING:
            states[i] = AudioBufState::playing;
            break;
        case NDSP_WBUF_DONE:
            states[i] = AudioBufState::done;
            break;
        default:
            states[i] = AudioBufState::free;
            break;
        }
    }

    ndspChnWaveBufClear(kChannel);
    for (auto& wb : impl_->wave_bufs) {
        wb.status = NDSP_WBUF_FREE;
    }
    // Start the next refill right after the slot that was actively playing (or oldest queued).
    impl_->next_buf = next_audio_slot_after_discard(states, impl_->next_buf);
}

} // namespace rd::ctr
