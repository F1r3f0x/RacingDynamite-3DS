#include "backend/ctr_audio.hpp"

#include <rd/core/engine.hpp>

#include <3ds.h>

#include <algorithm>
#include <array>
#include <cstring>

namespace rd::ctr {

namespace {
constexpr std::size_t kMaxBufCount = 6;
constexpr int kChannel = 0;
} // namespace

struct CtrAudio::Impl {
    bool available = false;
    rd::u32 sample_rate = 22050;
    rd::u32 frames_per_buf = 1024;
    std::size_t buf_count = 4;
    std::size_t next_buf = 0;
    rd::u64 mixed_frames = 0;
    rd::i16* pcm_slab = nullptr;
    std::array<ndspWaveBuf, kMaxBufCount> wave_bufs{};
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
        impl_->frames_per_buf = 2048u; // ~46.4 ms/buf, 4 bufs = ~185.8 ms (32 KiB LinRAM)
        impl_->buf_count = 4;
    } else {
        impl_->sample_rate = 22050u;
        impl_->frames_per_buf = 1024u; // ~46.4 ms/buf, 6 bufs = ~278.6 ms (24 KiB LinRAM)
        impl_->buf_count = 6;
    }

    // Missing sdmc:/3ds/dspfirm.cdc causes ndspInit() to fail gracefully on real 3DS.
    if (R_FAILED(ndspInit())) {
        impl_->available = false;
        return false;
    }

    const std::size_t samples_per_buf = static_cast<std::size_t>(impl_->frames_per_buf) * 2u;
    const std::size_t total_bytes = impl_->buf_count * samples_per_buf * sizeof(rd::i16);
    impl_->pcm_slab = static_cast<rd::i16*>(linearAlloc(total_bytes));
    if (!impl_->pcm_slab) {
        ndspExit();
        impl_->available = false;
        return false;
    }

    std::memset(impl_->pcm_slab, 0, total_bytes);
    std::memset(impl_->wave_bufs.data(), 0, sizeof(impl_->wave_bufs));

    ndspSetOutputMode(NDSP_OUTPUT_STEREO);
    ndspChnReset(kChannel);
    ndspChnInitParams(kChannel);
    ndspChnSetInterp(kChannel, NDSP_INTERP_LINEAR);
    ndspChnSetRate(kChannel, static_cast<float>(impl_->sample_rate));
    ndspChnSetFormat(kChannel, NDSP_FORMAT_STEREO_PCM16);

    float mix[12] = {};
    mix[0] = 1.0f;
    mix[1] = 1.0f;
    ndspChnSetMix(kChannel, mix);

    for (std::size_t i = 0; i < impl_->buf_count; ++i) {
        auto& wb = impl_->wave_bufs[i];
        wb.data_pcm16 = impl_->pcm_slab + i * samples_per_buf;
        wb.nsamples = impl_->frames_per_buf; // Stereo sample frames for NDSP_FORMAT_STEREO_PCM16
        wb.looping = false;
        wb.status = NDSP_WBUF_FREE;
    }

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

void CtrAudio::fill_audio(rd::Engine& engine) {
    if (!available()) return;

    const std::size_t samples_per_buf = static_cast<std::size_t>(impl_->frames_per_buf) * 2u;
    const std::size_t byte_size = samples_per_buf * sizeof(rd::i16);

    for (std::size_t iter = 0; iter < impl_->buf_count; ++iter) {
        auto& buf = impl_->wave_bufs[impl_->next_buf];
        if (buf.status != NDSP_WBUF_FREE && buf.status != NDSP_WBUF_DONE) {
            break;
        }

        engine.mix_audio(std::span<rd::i16>(buf.data_pcm16, samples_per_buf));
        buf.nsamples = impl_->frames_per_buf;
        buf.status = NDSP_WBUF_FREE;
        DSP_FlushDataCache(buf.data_pcm16, byte_size);
        ndspChnWaveBufAdd(kChannel, &buf);

        impl_->mixed_frames += impl_->frames_per_buf;
        impl_->next_buf = (impl_->next_buf + 1) % impl_->buf_count;
    }
}

void CtrAudio::submit_pcm_s16(std::span<const rd::i16> interleaved_stereo) {
    if (!available() || interleaved_stereo.size() < 2) return;

    auto& buf = impl_->wave_bufs[impl_->next_buf];
    if (buf.status != NDSP_WBUF_FREE && buf.status != NDSP_WBUF_DONE) {
        return;
    }

    const rd::u32 frames = static_cast<rd::u32>(
        std::min<std::size_t>(interleaved_stereo.size() / 2u, impl_->frames_per_buf));
    if (frames == 0) return;

    const std::size_t byte_size = static_cast<std::size_t>(frames) * 2u * sizeof(rd::i16);
    std::memcpy(buf.data_pcm16, interleaved_stereo.data(), byte_size);
    buf.nsamples = frames;
    buf.status = NDSP_WBUF_FREE;
    DSP_FlushDataCache(buf.data_pcm16, byte_size);
    ndspChnWaveBufAdd(kChannel, &buf);

    impl_->mixed_frames += frames;
    impl_->next_buf = (impl_->next_buf + 1) % impl_->buf_count;
}

void CtrAudio::discard_queued_audio() {
    if (!available()) return;

    ndspChnWaveBufClear(kChannel);
    for (std::size_t i = 0; i < impl_->buf_count; ++i) {
        impl_->wave_bufs[i].status = NDSP_WBUF_FREE;
    }
    impl_->next_buf = 0;
}

} // namespace rd::ctr
