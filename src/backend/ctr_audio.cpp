#include "backend/ctr_audio.hpp"

#include "backend/ctr_log.hpp"

#include <rd/core/engine.hpp>

#include <3ds.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <memory>
#include <unordered_map>
#include <vector>

namespace rd::ctr {

namespace {
// Channel 0 reserved idle (legacy PCM), Channel 1 exclusively owned by CtrCdAudio (music).
constexpr int kFirstHwCh = 2;
constexpr std::size_t kHwChCount = 8; // ndsp channels 2..9 (Ignition uses up to 6 race voices).

struct CachedPcm {
    std::weak_ptr<const rd::formats::SoundSampleData> owner;
    void* data = nullptr;
    std::size_t bytes = 0;
    rd::i32 length = 0;
    rd::i32 loop_start = 0;
    rd::i32 loop_length = 0;
    rd::i32 bits_per_sample = 8;
};

struct HwVoiceSlot {
    rd::u8 voice_slot = 0xFFu;
    rd::i16 generation = 0;
    const rd::formats::SoundSampleData* sample_ptr = nullptr;
    std::shared_ptr<const rd::formats::SoundSampleData> sample_keepalive;
    float last_rate = 0.0f;
    float last_gain = -1.0f;
    bool looping = false;
    bool finished = false;
    std::array<ndspWaveBuf, 2> wbuf{};
};

inline float compute_gain(rd::i32 voice_vol, rd::i32 master_vol, rd::u32 voice_limit) noexcept {
    const float v = static_cast<float>(std::max<rd::i32>(0, voice_vol)) * (1.0f / 65536.0f);
    const float m = static_cast<float>(std::max<rd::i32>(0, master_vol)) * (1.0f / 65536.0f);
    const float norm = 2.0f / static_cast<float>(std::max<rd::u32>(2u, voice_limit));
    return std::clamp(v * m * norm, 0.0f, 1.0f);
}

} // namespace

struct CtrAudio::Impl {
    bool available = false;
    rd::u32 sample_rate = 44100u;
    rd::u64 mixed_frames = 0;
    ::u64 last_sync_tick = 0;
    double frac_frames = 0.0;
    std::array<HwVoiceSlot, kHwChCount> hw_slots{};
    std::unordered_map<const rd::formats::SoundSampleData*, CachedPcm> pcm_cache;
    bool cache_alloc_warned = false;

    void stop_hw_slot(std::size_t idx) noexcept {
        auto& hs = hw_slots[idx];
        const int ch = kFirstHwCh + static_cast<int>(idx);
        ndspChnWaveBufClear(ch);
        ndspChnReset(ch);
        ndspChnInitParams(ch);
        ndspChnSetInterp(ch, NDSP_INTERP_LINEAR);
        hs.voice_slot = 0xFFu;
        hs.generation = 0;
        hs.sample_ptr = nullptr;
        hs.sample_keepalive.reset();
        hs.last_rate = 0.0f;
        hs.last_gain = -1.0f;
        hs.looping = false;
        hs.finished = false;
        std::memset(hs.wbuf.data(), 0, sizeof(hs.wbuf));
    }

    void prune_expired_cache() noexcept {
        for (auto it = pcm_cache.begin(); it != pcm_cache.end();) {
            if (it->second.owner.expired()) {
                if (it->second.data) linearFree(it->second.data);
                it = pcm_cache.erase(it);
            } else {
                ++it;
            }
        }
    }

    void clear_all_cache() noexcept {
        for (auto& kv : pcm_cache) {
            if (kv.second.data) linearFree(kv.second.data);
        }
        pcm_cache.clear();
        cache_alloc_warned = false;
    }

    const CachedPcm* get_or_upload_pcm(const std::shared_ptr<const rd::formats::SoundSampleData>& sample) {
        if (!sample || sample->length <= 0) return nullptr;
        const auto* ptr = sample.get();
        if (auto it = pcm_cache.find(ptr); it != pcm_cache.end()) {
            if (!it->second.owner.expired()) return &it->second;
            if (it->second.data) linearFree(it->second.data);
            pcm_cache.erase(it);
        }
        if (sample->bits_per_sample != 8 && sample->bits_per_sample != 16) return nullptr;
        const std::size_t stride = (sample->bits_per_sample == 16) ? 2u : 1u;
        const std::size_t bytes = static_cast<std::size_t>(sample->length) * stride;
        if (bytes == 0 || sample->pcm.size() < bytes) return nullptr;

        void* dst = linearAlloc(bytes);
        if (!dst) {
            prune_expired_cache();
            dst = linearAlloc(bytes);
        }
        if (!dst) {
            if (!cache_alloc_warned) {
                cache_alloc_warned = true;
                log_printf("AUDIO", "WARN: linearAlloc(%lu) failed for SFX sample (lin_free=%lu KiB)",
                           static_cast<unsigned long>(bytes),
                           static_cast<unsigned long>(linearSpaceFree() / 1024u));
            }
            return nullptr;
        }
        std::memcpy(dst, sample->pcm.data(), bytes);
        DSP_FlushDataCache(dst, static_cast<::u32>(bytes));

        CachedPcm entry{};
        entry.owner = sample;
        entry.data = dst;
        entry.bytes = bytes;
        entry.length = sample->length;
        entry.loop_start = sample->loop_start;
        entry.loop_length = sample->loop_length;
        entry.bits_per_sample = sample->bits_per_sample;
        auto [it, ok] = pcm_cache.emplace(ptr, std::move(entry));
        return ok ? &it->second : nullptr;
    }

    void start_hw_slot(std::size_t idx, rd::u8 vslot, rd::i16 gen,
                       const rd::audio::Voice& v, const CachedPcm& pcm, float gain) noexcept {
        stop_hw_slot(idx);
        auto& hs = hw_slots[idx];
        const int ch = kFirstHwCh + static_cast<int>(idx);
        const bool is16 = (pcm.bits_per_sample == 16);
        const std::size_t stride = is16 ? 2u : 1u;
        const rd::u32 total_len = static_cast<rd::u32>(pcm.length);
        const rd::u32 start_pos = std::min<rd::u32>(v.position_int, total_len - 1u);

        ndspChnSetFormat(ch, is16 ? NDSP_FORMAT_MONO_PCM16 : NDSP_FORMAT_MONO_PCM8);
        ndspChnSetInterp(ch, NDSP_INTERP_LINEAR);
        ndspChnSetRate(ch, static_cast<float>(v.frequency));
        float mix[12]{};
        mix[0] = gain;
        mix[1] = gain;
        ndspChnSetMix(ch, mix);

        auto* base = static_cast<rd::u8*>(pcm.data);
        auto bind_buf = [&](ndspWaveBuf& wb, rd::u32 offset, rd::u32 count, bool loop) {
            std::memset(&wb, 0, sizeof(wb));
            wb.data_pcm8 = reinterpret_cast<::s8*>(base + static_cast<std::size_t>(offset) * stride);
            wb.nsamples = count;
            wb.looping = loop;
            wb.status = NDSP_WBUF_FREE;
            ndspChnWaveBufAdd(ch, &wb);
        };

        const bool want_loop = (v.loop_remaining != 0) && (pcm.loop_start >= 0) &&
                               (pcm.loop_length > 0) &&
                               (static_cast<rd::i64>(pcm.loop_start) + pcm.loop_length <= pcm.length);
        if (!want_loop) {
            bind_buf(hs.wbuf[0], start_pos, total_len - start_pos, false);
        } else {
            const rd::u32 ls = static_cast<rd::u32>(pcm.loop_start);
            const rd::u32 ll = static_cast<rd::u32>(pcm.loop_length);
            const rd::u32 le = ls + ll;
            if (start_pos < ls) {
                bind_buf(hs.wbuf[0], start_pos, ls - start_pos, false);
                bind_buf(hs.wbuf[1], ls, ll, true);
            } else if (start_pos > ls && start_pos < le) {
                bind_buf(hs.wbuf[0], start_pos, le - start_pos, false);
                bind_buf(hs.wbuf[1], ls, ll, true);
            } else {
                bind_buf(hs.wbuf[0], ls, ll, true);
            }
        }

        hs.voice_slot = vslot;
        hs.generation = gen;
        hs.sample_ptr = v.sample.get();
        hs.sample_keepalive = v.sample;
        hs.last_rate = static_cast<float>(v.frequency);
        hs.last_gain = gain;
        hs.looping = want_loop;
        hs.finished = false;
    }
};

CtrAudio::CtrAudio() : impl_(std::make_unique<Impl>()) {}

CtrAudio::~CtrAudio() {
    close();
}

bool CtrAudio::open(rd::u32 sample_rate) {
    close();
    if (!impl_) impl_ = std::make_unique<Impl>();

    // Missing sdmc:/3ds/dspfirm.cdc causes ndspInit() to fail gracefully on real 3DS.
    if (R_FAILED(ndspInit())) {
        impl_->available = false;
        return false;
    }

    impl_->sample_rate = (sample_rate >= 11025u) ? sample_rate : 44100u;
    ndspSetOutputMode(NDSP_OUTPUT_STEREO);
    for (std::size_t i = 0; i < kHwChCount; ++i) {
        const int ch = kFirstHwCh + static_cast<int>(i);
        ndspChnReset(ch);
        ndspChnInitParams(ch);
        ndspChnSetInterp(ch, NDSP_INTERP_LINEAR);
    }

    impl_->mixed_frames = 0;
    impl_->frac_frames = 0.0;
    impl_->last_sync_tick = svcGetSystemTick();
    impl_->available = true;
    return true;
}

void CtrAudio::close() {
    if (!impl_) return;
    if (impl_->available) {
        for (std::size_t i = 0; i < kHwChCount; ++i) {
            impl_->stop_hw_slot(i);
        }
        impl_->clear_all_cache();
        ndspExit();
        impl_->available = false;
    } else {
        impl_->clear_all_cache();
    }
}

bool CtrAudio::available() const noexcept {
    return impl_ && impl_->available;
}

rd::u32 CtrAudio::sample_rate() const noexcept {
    return impl_ ? impl_->sample_rate : 44100u;
}

rd::u64 CtrAudio::mixed_frames() const noexcept {
    return impl_ ? impl_->mixed_frames : 0u;
}

void CtrAudio::reset_clock() noexcept {
    if (!available()) return;
    impl_->last_sync_tick = svcGetSystemTick();
    impl_->frac_frames = 0.0;
}

void CtrAudio::advance_clock(rd::Engine& engine) {
    if (!available()) return;

    const auto& ctx = engine.context();
    auto& mixer = engine.context().mixer;
    const ::u64 now_tick = svcGetSystemTick();
    const ::u64 dt_ticks = (now_tick >= impl_->last_sync_tick) ? (now_tick - impl_->last_sync_tick) : 0ULL;
    impl_->last_sync_tick = now_tick;

    if (ctx.platform.race_paused != 0 || ctx.game.race_load_stage != 0) {
        return;
    }

    const double dt_sec = std::clamp(
        static_cast<double>(dt_ticks) / static_cast<double>(SYSCLOCK_ARM11), 0.0, 2.0);
    const double total_frames = dt_sec * static_cast<double>(mixer.sample_rate()) + impl_->frac_frames;
    const rd::u32 frames = static_cast<rd::u32>(total_frames);
    impl_->frac_frames = total_frames - static_cast<double>(frames);

    if (frames > 0) {
        mixer.advance_voices(frames);
        impl_->mixed_frames += frames;
    }
}

void CtrAudio::fill_audio(rd::Engine& engine) {
    if (!available()) return;

    const auto& ctx = engine.context();
    auto& mixer = engine.context().mixer;
    if (ctx.platform.race_paused != 0 || ctx.game.race_load_stage != 0 ||
        mixer.disabled() || mixer.sample_rate() == 0) {
        for (std::size_t i = 0; i < kHwChCount; ++i) {
            if (impl_->hw_slots[i].voice_slot != 0xFFu) impl_->stop_hw_slot(i);
        }
        return;
    }

    const auto active = mixer.active_slots();
    const std::size_t limit = std::min<std::size_t>(
        std::max<rd::u32>(mixer.voice_limit(), 1u), kHwChCount);
    const rd::i32 master = mixer.master_volume();

    struct DesiredVoice {
        rd::u8 slot;
        rd::i16 gen;
        const rd::audio::Voice* voice;
        float gain;
    };
    std::array<DesiredVoice, kHwChCount> desired{};
    std::size_t desired_count = 0;

    for (std::size_t i = 0; i < active.size() && desired_count < limit; ++i) {
        const rd::u8 vslot = active[i];
        const auto& v = mixer.voice(vslot);
        if (v.frequency == 0 || !v.sample || v.sample->length <= 0 ||
            v.position_int >= static_cast<rd::u32>(v.sample->length)) {
            continue;
        }
        const float gain = compute_gain(v.volume, master, mixer.voice_limit());
        desired[desired_count++] = DesiredVoice{vslot, mixer.voice_generation(vslot), &v, gain};
    }

    // Stop any hardware channel whose core voice retired, was evicted, or finished playing.
    std::array<bool, kHwChCount> matched_desired{};
    for (std::size_t hi = 0; hi < kHwChCount; ++hi) {
        auto& hs = impl_->hw_slots[hi];
        if (hs.voice_slot == 0xFFu) continue;
        const int ch = kFirstHwCh + static_cast<int>(hi);
        int match = -1;
        for (std::size_t di = 0; di < desired_count; ++di) {
            if (!matched_desired[di] &&
                desired[di].slot == hs.voice_slot &&
                desired[di].gen == hs.generation &&
                desired[di].voice->sample.get() == hs.sample_ptr) {
                match = static_cast<int>(di);
                break;
            }
        }
        if (match < 0) {
            impl_->stop_hw_slot(hi);
            continue;
        }
        matched_desired[static_cast<std::size_t>(match)] = true;
        if (!hs.looping && hs.wbuf[0].status == NDSP_WBUF_DONE) {
            hs.finished = true;
        }
        if (hs.finished) {
            continue;
        }
        const auto& d = desired[static_cast<std::size_t>(match)];
        const float rate = static_cast<float>(d.voice->frequency);
        if (std::fabs(rate - hs.last_rate) > 1.0f) {
            ndspChnSetRate(ch, rate);
            hs.last_rate = rate;
        }
        if (std::fabs(d.gain - hs.last_gain) > 0.002f) {
            float mix[12]{};
            mix[0] = d.gain;
            mix[1] = d.gain;
            ndspChnSetMix(ch, mix);
            hs.last_gain = d.gain;
        }
    }

    // Start newly audible voices on free hardware channels.
    for (std::size_t di = 0; di < desired_count; ++di) {
        if (matched_desired[di]) continue;
        std::size_t free_hi = kHwChCount;
        for (std::size_t hi = 0; hi < kHwChCount; ++hi) {
            if (impl_->hw_slots[hi].voice_slot == 0xFFu) {
                free_hi = hi;
                break;
            }
        }
        if (free_hi >= kHwChCount) break;
        const auto& d = desired[di];
        const CachedPcm* pcm = impl_->get_or_upload_pcm(d.voice->sample);
        if (!pcm) continue;
        impl_->start_hw_slot(free_hi, d.slot, d.gen, *d.voice, *pcm, d.gain);
    }

    // If engine.tick() itself stalled on a load screen, do not fast-forward
    // brand-new sounds triggered during that tick on the next frame.
    const ::u64 end_tick = svcGetSystemTick();
    const ::u64 tick_dt = (end_tick >= impl_->last_sync_tick) ? (end_tick - impl_->last_sync_tick) : 0ULL;
    const double tick_sec = static_cast<double>(tick_dt) / static_cast<double>(SYSCLOCK_ARM11);
    if (tick_sec > 0.1) {
        impl_->last_sync_tick = end_tick;
        impl_->frac_frames = 0.0;
    }
}

void CtrAudio::submit_pcm_s16(std::span<const rd::i16>) {
    // SFX voices now mix directly in TeakLite DSP hardware channels 2..9.
}

void CtrAudio::discard_queued_audio() {
    if (!available()) return;
    for (std::size_t i = 0; i < kHwChCount; ++i) {
        impl_->stop_hw_slot(i);
    }
    impl_->prune_expired_cache();
    impl_->last_sync_tick = svcGetSystemTick();
    impl_->frac_frames = 0.0;
}

} // namespace rd::ctr
