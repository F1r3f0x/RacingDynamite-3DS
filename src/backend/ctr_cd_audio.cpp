#include "backend/ctr_cd_audio.hpp"

#include "backend/ctr_log.hpp"

#include <3ds.h>
#include <tremor/ivorbisfile.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <sys/stat.h>

namespace rd::ctr {
namespace {

constexpr rd::i64 kCdRate = 44100;
constexpr rd::i64 kSector = kCdRate / 75; // 588 frames per 75 Hz CD sector
constexpr std::size_t kHwBufCount = 12; // ~92.9 ms @ 44.1 kHz, 12 bufs = ~1.11 s (192 KiB LinRAM)
constexpr rd::u32 kHwFramesPerBuf = 4096;

std::string to_lower_ascii(std::string_view text) {
    std::string out(text);
    for (char& ch : out) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return out;
}

std::string join_path(const std::string& dir, std::string_view name) {
    if (dir.empty()) return std::string(name);
    if (dir.back() == '/') return dir + std::string(name);
    return dir + "/" + std::string(name);
}

int extension_priority(std::string_view ext_lower) noexcept {
    if (ext_lower == ".ogg") return 0;
    if (ext_lower == ".wav") return 1;
    return -1;
}

bool matches_track_stem(std::string_view stem_lower, rd::i32 track) {
    const std::string plain = std::to_string(track);
    const std::string padded = (track < 10 ? "0" : "") + plain;
    return stem_lower == ("track" + padded) || stem_lower == ("track" + plain) ||
           stem_lower == ("track_" + padded) || stem_lower == ("track_" + plain) ||
           stem_lower == ("track-" + padded) || stem_lower == ("track-" + plain) ||
           stem_lower == padded || stem_lower == ("ignition" + padded) ||
           stem_lower == ("ignition_" + padded) || stem_lower == ("ignition-" + padded);
}

rd::u16 read_u16_le(const rd::u8* p) noexcept {
    return static_cast<rd::u16>(p[0] | (static_cast<rd::u16>(p[1]) << 8));
}

rd::u32 read_u32_le(const rd::u8* p) noexcept {
    return static_cast<rd::u32>(p[0]) | (static_cast<rd::u32>(p[1]) << 8) |
           (static_cast<rd::u32>(p[2]) << 16) | (static_cast<rd::u32>(p[3]) << 24);
}

struct WavInfo {
    rd::i32 sample_rate = 0;
    rd::i32 channels = 0;
    rd::i64 total_pcm = 0;
    rd::i64 data_offset = 0;
};

bool probe_wav_file(const std::string& path, WavInfo& out) {
    std::FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) return false;

    rd::u8 hdr[12]{};
    if (std::fread(hdr, 1, sizeof(hdr), fp) != sizeof(hdr) ||
        std::memcmp(hdr, "RIFF", 4) != 0 || std::memcmp(hdr + 8, "WAVE", 4) != 0) {
        std::fclose(fp);
        return false;
    }

    bool have_fmt = false;
    bool have_data = false;
    rd::u16 audio_fmt = 0;
    rd::u16 channels = 0;
    rd::u32 sample_rate = 0;
    rd::u16 bits_per_sample = 0;
    rd::i64 data_offset = 0;
    rd::u32 data_size = 0;

    while (!have_fmt || !have_data) {
        rd::u8 chdr[8]{};
        if (std::fread(chdr, 1, sizeof(chdr), fp) != sizeof(chdr)) break;
        const rd::u32 chunk_size = read_u32_le(chdr + 4);
        const long chunk_start = std::ftell(fp);
        if (chunk_start < 0) break;

        if (std::memcmp(chdr, "fmt ", 4) == 0 && chunk_size >= 16) {
            rd::u8 fmt[16]{};
            if (std::fread(fmt, 1, sizeof(fmt), fp) != sizeof(fmt)) break;
            audio_fmt = read_u16_le(fmt + 0);
            channels = read_u16_le(fmt + 2);
            sample_rate = read_u32_le(fmt + 4);
            bits_per_sample = read_u16_le(fmt + 14);
            have_fmt = true;
        } else if (std::memcmp(chdr, "data", 4) == 0) {
            data_offset = static_cast<rd::i64>(chunk_start);
            data_size = chunk_size;
            have_data = true;
        }

        const long next_pos = chunk_start + static_cast<long>(chunk_size) + (chunk_size & 1u);
        if (std::fseek(fp, next_pos, SEEK_SET) != 0) break;
    }

    std::fclose(fp);

    if (!have_fmt || !have_data || audio_fmt != 1 || bits_per_sample != 16 ||
        (channels != 1 && channels != 2) || sample_rate == 0) {
        return false;
    }

    const rd::i64 total_pcm = static_cast<rd::i64>(data_size) / (static_cast<rd::i64>(channels) * 2);
    if (total_pcm <= 0) return false;

    out.sample_rate = static_cast<rd::i32>(sample_rate);
    out.channels = static_cast<rd::i32>(channels);
    out.total_pcm = total_pcm;
    out.data_offset = data_offset;
    return true;
}

bool probe_ogg_file(const std::string& path, rd::i32& sample_rate, rd::i32& channels,
                    rd::i64& total_pcm) {
    std::FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) return false;

    OggVorbis_File vf{};
    if (ov_open(fp, &vf, nullptr, 0) != 0) {
        std::fclose(fp);
        return false;
    }

    vorbis_info* vi = ov_info(&vf, -1);
    const ogg_int64_t total = ov_pcm_total(&vf, -1);
    bool ok = false;
    if (vi && (vi->channels == 1 || vi->channels == 2) && vi->rate > 0 && total > 0) {
        sample_rate = static_cast<rd::i32>(vi->rate);
        channels = static_cast<rd::i32>(vi->channels);
        total_pcm = static_cast<rd::i64>(total);
        ok = true;
    }
    ov_clear(&vf); // Closes fp automatically.
    return ok;
}

bool valid_tracks(const std::vector<rd::hal::CdTrackInfo>& tracks, rd::i32 leadout) {
    if (tracks.empty() || tracks.size() > 99 || leadout <= 0 || leadout > 100 * 60 * 75) return false;
    for (std::size_t i = 0; i < tracks.size(); ++i) {
        const auto& t = tracks[i];
        const rd::i32 end = (i + 1 < tracks.size()) ? tracks[i + 1].start_frame : leadout;
        if (t.track != static_cast<rd::i32>(i + 1) || t.start_frame < 0 || t.start_frame >= end ||
            static_cast<rd::i64>(t.start_frame) + t.length_frames != end ||
            t.start_msf.to_frames() != t.start_frame) {
            return false;
        }
    }
    return true;
}

void apply_channel_volume(int channel, bool enabled) {
    float mix[12] = {};
    // Leave 0.45f headroom for SFX channels 2..9 so loud 320 kbps OGG tracks + SFX never clip DSP master.
    const float vol = enabled ? 0.55f : 0.0f;
    mix[0] = vol;
    mix[1] = vol;
    ndspChnSetMix(channel, mix);
}

struct LockGuard {
    LightLock* lock;
    explicit LockGuard(LightLock* l) : lock(l) {
        if (lock) LightLock_Lock(lock);
    }
    ~LockGuard() {
        if (lock) LightLock_Unlock(lock);
    }
    LockGuard(const LockGuard&) = delete;
    LockGuard& operator=(const LockGuard&) = delete;
};

} // namespace

struct CtrCdAudio::Stream {
    bool is_ogg = false;
    bool ogg_open = false;
    OggVorbis_File vf{};
    std::FILE* wav_fp = nullptr;
    rd::i32 track = 0;
    rd::i32 sample_rate = 0;
    rd::i32 channels = 0;
    rd::i64 total_pcm = 0;
    rd::i64 data_offset = 0;

    // Software-fallback decode buffer.
    std::array<rd::i16, 4096> pcm{}; // 2048 stereo frames (8 KiB)
    rd::i64 begin = 0;
    rd::i64 valid = 0;

    // Current decoder file cursor (in PCM frames) for bulk streaming.
    rd::i64 file_pos = 0;

    ~Stream() {
        if (ogg_open) {
            ov_clear(&vf);
            ogg_open = false;
        }
        if (wav_fp) {
            std::fclose(wav_fp);
            wav_fp = nullptr;
        }
    }

    bool open(rd::i32 track_num, const TrackEntry& entry) {
        track = track_num;
        is_ogg = entry.is_ogg;
        sample_rate = entry.sample_rate;
        channels = entry.channels;
        total_pcm = entry.total_pcm;
        data_offset = entry.data_offset;
        begin = 0;
        valid = 0;
        file_pos = 0;

        if (is_ogg) {
            std::FILE* fp = std::fopen(entry.path.c_str(), "rb");
            if (!fp) return false;
            if (ov_open(fp, &vf, nullptr, 0) != 0) {
                std::fclose(fp);
                return false;
            }
            ogg_open = true;
            return true;
        }

        wav_fp = std::fopen(entry.path.c_str(), "rb");
        if (!wav_fp) return false;
        if (std::fseek(wav_fp, static_cast<long>(data_offset), SEEK_SET) != 0) {
            std::fclose(wav_fp);
            wav_fp = nullptr;
            return false;
        }
        return true;
    }

    // Bulk decode directly into dst (for Core 1 ndsp waveBufs — zero intermediate copy).
    rd::i64 read_bulk(rd::i64 pos, rd::i16* dst, rd::i64 max_frames) {
        if (pos < 0 || pos >= total_pcm || max_frames <= 0) return 0;
        const rd::i64 frame_bytes = static_cast<rd::i64>(channels) * 2;
        const rd::i64 want_frames = std::min<rd::i64>(max_frames, total_pcm - pos);
        if (want_frames <= 0) return 0;

        if (is_ogg) {
            if (pos != file_pos) {
                if (ov_pcm_seek(&vf, static_cast<ogg_int64_t>(pos)) != 0) return 0;
                file_pos = pos;
            }
            const int target_bytes = static_cast<int>(want_frames * frame_bytes);
            int got_bytes = 0;
            int bitstream = 0;
            while (got_bytes < target_bytes) {
                const long ret = ov_read(&vf,
                                         reinterpret_cast<char*>(dst) + got_bytes,
                                         target_bytes - got_bytes,
                                         &bitstream);
                if (ret == OV_HOLE) continue;
                if (ret <= 0) break;
                got_bytes += static_cast<int>(ret);
            }
            const rd::i64 got_frames = got_bytes / frame_bytes;
            file_pos += got_frames;
            return got_frames;
        }

        if (pos != file_pos) {
            const long byte_pos = static_cast<long>(data_offset + pos * frame_bytes);
            if (std::fseek(wav_fp, byte_pos, SEEK_SET) != 0) return 0;
            file_pos = pos;
        }
        const std::size_t got = std::fread(dst, static_cast<std::size_t>(frame_bytes),
                                           static_cast<std::size_t>(want_frames), wav_fp);
        const rd::i64 got_frames = static_cast<rd::i64>(got);
        file_pos += got_frames;
        return got_frames;
    }

    bool refill(rd::i64 pos) {
        const rd::i64 max_frames = static_cast<rd::i64>(pcm.size()) / channels;
        const rd::i64 got = read_bulk(pos, pcm.data(), max_frames);
        begin = pos;
        valid = got;
        return valid > 0;
    }

    bool read(rd::i64 pos, std::array<rd::i16, 2>& pair) {
        if (pos < 0 || pos >= total_pcm) {
            pair = {0, 0};
            return true;
        }
        if (pos < begin || pos >= begin + valid) {
            if (!refill(pos)) return false;
        }
        const rd::i64 rel = pos - begin;
        if (channels == 1) {
            const rd::i16 s = pcm[static_cast<std::size_t>(rel)];
            pair = {s, s};
        } else {
            const std::size_t idx = static_cast<std::size_t>(rel) * 2u;
            pair = {pcm[idx], pcm[idx + 1]};
        }
        return true;
    }
};

struct CtrCdAudio::HwStream {
    LightLock lock{};
    LightEvent wake_event{};
    LightEvent parked_event{};
    Thread thread = nullptr;
    int channel = 1;
    int thread_core = -1;
    bool active = false;
    volatile bool quit = false;
    bool suspended = false;
    bool worker_parked = false;
    bool skip_next_underrun = false;

    rd::u32 cmd_generation = 0;
    rd::u32 applied_generation = 0;
    bool reached_end = false;
    bool vol_dirty = false;
    bool stream_started = false;
    rd::u32 underrun_count = 0;
    double last_decode_ms = 0.0;

    rd::i16* pcm_slab = nullptr;
    std::array<ndspWaveBuf, kHwBufCount> wave_bufs{};
    std::size_t next_buf = 0;

    // Exclusively owned by the worker thread when active.
    std::unique_ptr<Stream> worker_stream;
    rd::i32 worker_rate = 0;
    rd::i32 worker_channels = 0;

    static void ndsp_callback(void* arg) {
        auto* self = static_cast<HwStream*>(arg);
        if (self && !self->quit) {
            LightEvent_Signal(&self->wake_event);
        }
    }

    static void thread_entry(void* arg) {
        static_cast<CtrCdAudio*>(arg)->hw_thread_loop();
    }
};

CtrCdAudio::CtrCdAudio(std::string music_dir) : music_dir_(std::move(music_dir)) {}

CtrCdAudio::~CtrCdAudio() {
    detach_ndsp();
}

bool CtrCdAudio::hw_streaming() const noexcept {
    return hw_ && hw_->active;
}

int CtrCdAudio::hw_thread_core() const noexcept {
    return hw_ ? hw_->thread_core : -1;
}

rd::u32 CtrCdAudio::hw_underruns() const noexcept {
    if (!hw_) return 0u;
    LockGuard guard(&hw_->lock);
    return hw_->underrun_count;
}

double CtrCdAudio::hw_decode_ms() const noexcept {
    if (!hw_) return 0.0;
    LockGuard guard(&hw_->lock);
    return hw_->last_decode_ms;
}

bool CtrCdAudio::attach_ndsp_channel(int channel) {
    detach_ndsp();
    if (channel < 0 || channel > 23) return false;

    auto hw = std::make_unique<HwStream>();
    LightLock_Init(&hw->lock);
    LightEvent_Init(&hw->wake_event, RESET_ONESHOT);
    LightEvent_Init(&hw->parked_event, RESET_STICKY);
    hw->channel = channel;

    const std::size_t samples_per_buf = static_cast<std::size_t>(kHwFramesPerBuf) * 2u;
    const std::size_t total_bytes = kHwBufCount * samples_per_buf * sizeof(rd::i16);
    hw->pcm_slab = static_cast<rd::i16*>(linearAlloc(total_bytes));
    if (!hw->pcm_slab) return false;

    std::memset(hw->pcm_slab, 0, total_bytes);
    std::memset(hw->wave_bufs.data(), 0, sizeof(hw->wave_bufs));
    for (std::size_t i = 0; i < kHwBufCount; ++i) {
        hw->wave_bufs[i].data_pcm16 = hw->pcm_slab + i * samples_per_buf;
        hw->wave_bufs[i].nsamples = kHwFramesPerBuf;
        hw->wave_bufs[i].looping = false;
        hw->wave_bufs[i].status = NDSP_WBUF_FREE;
    }

    ndspChnReset(channel);
    ndspChnInitParams(channel);
    ndspChnSetInterp(channel, NDSP_INTERP_POLYPHASE);
    ndspChnSetRate(channel, static_cast<float>(kCdRate));
    ndspChnSetFormat(channel, NDSP_FORMAT_STEREO_PCM16);
    apply_channel_volume(channel, audio_enabled_ && !user_muted_);
    hw->worker_rate = static_cast<rd::i32>(kCdRate);
    hw->worker_channels = 2;

    hw_ = std::move(hw);
    hw_->active = true;

    ndspSetCallback(HwStream::ndsp_callback, hw_.get());

    ::s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    prio = std::clamp<::s32>(prio - 1, 0x18, 0x3F);

    // Prefer Core 1 (system core, unlocked via APT_SetAppCpuTimeLimit(30)).
    // Use 128 KiB stack so Tremor ov_open()/ov_read() + newlib stdio never overflow on real hardware.
    hw_->thread = threadCreate(HwStream::thread_entry, this, 128 * 1024, prio, 1, false);
    if (hw_->thread) {
        hw_->thread_core = 1;
    } else {
        hw_->thread = threadCreate(HwStream::thread_entry, this, 128 * 1024, prio, -1, false);
        hw_->thread_core = hw_->thread ? 0 : -1;
    }

    if (!hw_->thread) {
        log_printf("MUSIC", "ERROR: threadCreate failed for ndsp ch=%d", channel);
        ndspSetCallback(nullptr, nullptr);
        ndspChnReset(channel);
        linearFree(hw_->pcm_slab);
        hw_.reset();
        return false;
    }

    log_printf("MUSIC", "attached ndsp ch=%d core=%d stack=128KiB", channel, hw_->thread_core);
    return true;
}

void CtrCdAudio::detach_ndsp() {
    if (!hw_) return;

    ndspSetCallback(nullptr, nullptr);
    {
        LockGuard guard(&hw_->lock);
        hw_->quit = true;
        hw_->suspended = false;
        playing_ = false;
        ++hw_->cmd_generation;
    }
    LightEvent_Signal(&hw_->wake_event);

    if (hw_->thread) {
        threadJoin(hw_->thread, UINT64_MAX);
        threadFree(hw_->thread);
        hw_->thread = nullptr;
    }

    ndspChnWaveBufClear(hw_->channel);
    ndspChnReset(hw_->channel);
    hw_->worker_stream.reset();

    if (hw_->pcm_slab) {
        linearFree(hw_->pcm_slab);
        hw_->pcm_slab = nullptr;
    }
    hw_->active = false;
    hw_.reset();
}

void CtrCdAudio::set_suspended(bool suspended) {
    if (!hw_ || !hw_->active) return;
    bool need_wait = false;
    {
        LockGuard guard(&hw_->lock);
        if (hw_->suspended == suspended) return;
        hw_->suspended = suspended;
        if (suspended) {
            need_wait = !hw_->worker_parked;
            if (need_wait) LightEvent_Clear(&hw_->parked_event);
        } else {
            hw_->skip_next_underrun = true;
        }
    }
    LightEvent_Signal(&hw_->wake_event);
    if (need_wait) {
        LightEvent_WaitTimeout(&hw_->parked_event, 200'000'000LL);
    }
}

void CtrCdAudio::hw_thread_loop() {
    auto* hw = hw_.get();
    if (!hw) return;

    auto wait_while_suspended = [&]() -> bool {
        for (;;) {
            {
                LockGuard guard(&hw->lock);
                if (hw->quit) {
                    hw->worker_parked = false;
                    return false;
                }
                if (!hw->suspended) {
                    hw->worker_parked = false;
                    return true;
                }
                hw->worker_parked = true;
            }
            LightEvent_Signal(&hw->parked_event);
            LightEvent_Wait(&hw->wake_event);
        }
    };

    while (!hw->quit) {
        if (!wait_while_suspended()) break;
        bool need_apply = false;
        bool need_vol = false;
        bool cmd_playing = false;
        bool cmd_enabled = true;
        rd::i32 cmd_track = 0;
        rd::i64 cmd_sample = 0;
        rd::i64 cmd_end_sample = 0;
        rd::u32 cmd_gen = 0;

        {
            LockGuard guard(&hw->lock);
            if (hw->quit) break;
            cmd_gen = hw->cmd_generation;
            need_apply = (cmd_gen != hw->applied_generation);
            need_vol = hw->vol_dirty;
            hw->vol_dirty = false;
            cmd_playing = playing_;
            cmd_enabled = audio_enabled_ && !user_muted_;
            cmd_track = current_track_;
            cmd_sample = sample_;
            cmd_end_sample = end_sample_;
        }

        if (need_vol && !need_apply) {
            apply_channel_volume(hw->channel, cmd_enabled);
        }

        if (need_apply) {
            bool any_was_busy = false;
            for (const auto& wb : hw->wave_bufs) {
                if (wb.status == NDSP_WBUF_QUEUED || wb.status == NDSP_WBUF_PLAYING) {
                    any_was_busy = true;
                    break;
                }
            }
            ndspChnWaveBufClear(hw->channel);
            if (any_was_busy) {
                // Allow one 4.89 ms DSP frame to drain so DMA never reads overwritten slab bytes.
                svcSleepThread(6'000'000LL);
            }
            for (auto& wb : hw->wave_bufs) {
                wb.status = NDSP_WBUF_FREE;
            }
            hw->next_buf = 0;
            hw->reached_end = false;
            hw->stream_started = false;
            hw->applied_generation = cmd_gen;

            if (!cmd_playing) {
                LightEvent_WaitTimeout(&hw->wake_event, 50'000'000LL);
                continue;
            }

            if (!select_track_unlocked(cmd_track, hw->worker_stream)) {
                LockGuard guard(&hw->lock);
                if (hw->cmd_generation == cmd_gen) playing_ = false;
                continue;
            }

            if (hw->worker_stream) {
                const auto sr = hw->worker_stream->sample_rate;
                const auto ch = hw->worker_stream->channels;
                if (sr != hw->worker_rate || ch != hw->worker_channels) {
                    ndspChnReset(hw->channel);
                    ndspChnInitParams(hw->channel);
                    ndspChnSetInterp(hw->channel, NDSP_INTERP_POLYPHASE);
                    ndspChnSetRate(hw->channel, static_cast<float>(sr));
                    ndspChnSetFormat(hw->channel,
                                     ch == 1 ? NDSP_FORMAT_MONO_PCM16 : NDSP_FORMAT_STEREO_PCM16);
                    hw->worker_rate = sr;
                    hw->worker_channels = ch;
                }
                apply_channel_volume(hw->channel, cmd_enabled);
            }

            // Pre-fill up to 4 wave buffers (~371 ms cushion) before queueing so
            // heavy SD card I/O during initial menu/track load cannot starve music.
            std::size_t prefilled = 0;
            constexpr std::size_t kPrefillCount = 4;
            for (std::size_t p = 0; p < kPrefillCount; ++p) {
                if (hw->quit || hw->reached_end) break;
                {
                    LockGuard guard(&hw->lock);
                    if (hw->suspended || hw->cmd_generation != hw->applied_generation || !playing_) {
                        prefilled = 0;
                        break;
                    }
                    cmd_track = current_track_;
                    cmd_sample = sample_;
                    cmd_end_sample = end_sample_;
                }
                if (cmd_track < 1 || static_cast<std::size_t>(cmd_track) > tracks_.size()) {
                    hw->reached_end = true;
                    break;
                }
                const auto& tinfo = tracks_[static_cast<std::size_t>(cmd_track - 1)];
                if (hw->worker_stream->track != cmd_track) {
                    break;
                }
                const rd::i64 track_start_sample = static_cast<rd::i64>(tinfo.start_frame) * kSector;
                const rd::i64 track_end_sample =
                    static_cast<rd::i64>(tinfo.start_frame + tinfo.length_frames) * kSector;
                const rd::i64 limit_sample = std::min(cmd_end_sample, track_end_sample);
                const rd::i64 rem_cd_samples = limit_sample - cmd_sample;
                if (rem_cd_samples <= 0) {
                    LockGuard guard(&hw->lock);
                    if (hw->cmd_generation != hw->applied_generation) {
                        prefilled = 0;
                        break;
                    }
                    if (cmd_sample >= cmd_end_sample) {
                        sample_ = cmd_end_sample;
                        current_frame_ = static_cast<rd::i32>(cmd_end_sample / kSector) - 1;
                        hw->reached_end = true;
                    }
                    break;
                }
                const rd::i64 src_rate = hw->worker_stream->sample_rate;
                const rd::i32 channels = hw->worker_stream->channels;
                const rd::i64 offset_cd = cmd_sample - track_start_sample;
                const rd::i64 src_pos =
                    (src_rate == kCdRate) ? offset_cd : ((offset_cd * src_rate) / kCdRate);
                const rd::i64 rem_src_frames =
                    (src_rate == kCdRate)
                        ? rem_cd_samples
                        : std::max<rd::i64>(1, (rem_cd_samples * src_rate + kCdRate - 1) / kCdRate);
                const rd::i64 want_frames =
                    std::min<rd::i64>(static_cast<rd::i64>(kHwFramesPerBuf), rem_src_frames);
                auto& buf = hw->wave_bufs[p];
                const ::u64 dec_t0 = svcGetSystemTick();
                const rd::i64 got_frames =
                    hw->worker_stream->read_bulk(src_pos, buf.data_pcm16, want_frames);
                const ::u64 dec_t1 = svcGetSystemTick();
                const double dec_ms =
                    static_cast<double>(dec_t1 - dec_t0) * (1000.0 / static_cast<double>(SYSCLOCK_ARM11));
                if (got_frames <= 0) {
                    hw->reached_end = (limit_sample >= cmd_end_sample);
                    break;
                }
                bool found_nonzero = false;
                const std::size_t total_i16 =
                    static_cast<std::size_t>(got_frames) * static_cast<std::size_t>(channels);
                for (std::size_t k = 0; k < total_i16; k += 16) {
                    if (buf.data_pcm16[k] != 0) {
                        found_nonzero = true;
                        break;
                    }
                }
                buf.nsamples = static_cast<rd::u32>(got_frames);
                buf.status = NDSP_WBUF_FREE;
                DSP_FlushDataCache(buf.data_pcm16, total_i16 * sizeof(rd::i16));
                {
                    LockGuard guard(&hw->lock);
                    if (!hw->suspended && dec_ms < 5000.0) {
                        hw->last_decode_ms = dec_ms;
                    }
                    if (hw->suspended || hw->cmd_generation != hw->applied_generation || !playing_) {
                        prefilled = 0;
                        break;
                    }
                    const rd::i64 advance_cd =
                        (src_rate == kCdRate)
                            ? got_frames
                            : std::max<rd::i64>(1, (got_frames * kCdRate + src_rate / 2) / src_rate);
                    sample_ = std::min(cmd_end_sample, sample_ + advance_cd);
                    mixed_music_frames_ += static_cast<rd::u64>(got_frames);
                    if (found_nonzero) nonzero_output_ = true;
                    if (sample_ >= cmd_end_sample) {
                        current_frame_ = static_cast<rd::i32>(cmd_end_sample / kSector) - 1;
                        hw->reached_end = true;
                    } else {
                        current_frame_ = static_cast<rd::i32>(sample_ / kSector);
                        while (current_track_ < static_cast<rd::i32>(tracks_.size()) &&
                               current_frame_ >=
                                   tracks_[static_cast<std::size_t>(current_track_ - 1)].start_frame +
                                       tracks_[static_cast<std::size_t>(current_track_ - 1)].length_frames) {
                            ++current_track_;
                        }
                    }
                }
                ++prefilled;
            }
            if (prefilled > 0) {
                LockGuard guard(&hw->lock);
                if (hw->cmd_generation == hw->applied_generation && playing_) {
                    for (std::size_t k = 0; k < prefilled; ++k) {
                        ndspChnWaveBufAdd(hw->channel, &hw->wave_bufs[k]);
                    }
                    hw->next_buf = prefilled % kHwBufCount;
                    hw->stream_started = true;
                }
            }
        }

        if (!cmd_playing || !hw->worker_stream) {
            LightEvent_WaitTimeout(&hw->wake_event, 50'000'000LL);
            continue;
        }

        if (hw->reached_end) {
            bool any_busy = false;
            for (const auto& wb : hw->wave_bufs) {
                if (wb.status == NDSP_WBUF_QUEUED || wb.status == NDSP_WBUF_PLAYING) {
                    any_busy = true;
                    break;
                }
            }
            if (!any_busy) {
                LockGuard guard(&hw->lock);
                if (hw->cmd_generation == hw->applied_generation) {
                    playing_ = false;
                }
            }
            LightEvent_WaitTimeout(&hw->wake_event, 50'000'000LL);
            continue;
        }

        // Detect Core 1 audio starvation: all queued buffers drained before we woke up.
        if (hw->stream_started) {
            bool any_busy = false;
            for (const auto& wb : hw->wave_bufs) {
                if (wb.status == NDSP_WBUF_QUEUED || wb.status == NDSP_WBUF_PLAYING) {
                    any_busy = true;
                    break;
                }
            }
            if (!any_busy) {
                LockGuard guard(&hw->lock);
                if (hw->skip_next_underrun) {
                    hw->skip_next_underrun = false;
                } else {
                    ++hw->underrun_count;
                }
            } else {
                LockGuard guard(&hw->lock);
                hw->skip_next_underrun = false;
            }
        }

        // Fill all available wave buffers in the ring.
        for (std::size_t iter = 0; iter < kHwBufCount; ++iter) {
            if (hw->quit || hw->reached_end) break;

            // Abort early if Core 0 issued a new seek/play/stop command or suspended.
            {
                LockGuard guard(&hw->lock);
                if (hw->suspended || hw->cmd_generation != hw->applied_generation || !playing_) break;
                cmd_track = current_track_;
                cmd_sample = sample_;
                cmd_end_sample = end_sample_;
            }

            auto& buf = hw->wave_bufs[hw->next_buf];
            if (buf.status != NDSP_WBUF_FREE && buf.status != NDSP_WBUF_DONE) {
                break;
            }

            if (cmd_track < 1 || static_cast<std::size_t>(cmd_track) > tracks_.size()) {
                hw->reached_end = true;
                break;
            }

            const auto& tinfo = tracks_[static_cast<std::size_t>(cmd_track - 1)];
            if (hw->worker_stream->track != cmd_track) {
                if (!select_track_unlocked(cmd_track, hw->worker_stream)) {
                    hw->reached_end = true;
                    break;
                }
                const auto sr = hw->worker_stream->sample_rate;
                const auto ch = hw->worker_stream->channels;
                if (sr != hw->worker_rate || ch != hw->worker_channels) {
                    ndspChnSetRate(hw->channel, static_cast<float>(sr));
                    ndspChnSetFormat(hw->channel,
                                     ch == 1 ? NDSP_FORMAT_MONO_PCM16 : NDSP_FORMAT_STEREO_PCM16);
                    hw->worker_rate = sr;
                    hw->worker_channels = ch;
                }
            }

            const rd::i64 track_start_sample = static_cast<rd::i64>(tinfo.start_frame) * kSector;
            const rd::i64 track_end_sample =
                static_cast<rd::i64>(tinfo.start_frame + tinfo.length_frames) * kSector;
            const rd::i64 limit_sample = std::min(cmd_end_sample, track_end_sample);
            const rd::i64 rem_cd_samples = limit_sample - cmd_sample;
            if (rem_cd_samples <= 0) {
                LockGuard guard(&hw->lock);
                if (hw->cmd_generation != hw->applied_generation) break;
                if (cmd_sample >= cmd_end_sample) {
                    sample_ = cmd_end_sample;
                    current_frame_ = static_cast<rd::i32>(cmd_end_sample / kSector) - 1;
                    hw->reached_end = true;
                } else {
                    ++current_track_;
                    current_frame_ = static_cast<rd::i32>(sample_ / kSector);
                }
                continue;
            }

            const rd::i64 src_rate = hw->worker_stream->sample_rate;
            const rd::i32 channels = hw->worker_stream->channels;
            const rd::i64 offset_cd = cmd_sample - track_start_sample;
            const rd::i64 src_pos =
                (src_rate == kCdRate) ? offset_cd : ((offset_cd * src_rate) / kCdRate);
            const rd::i64 rem_src_frames =
                (src_rate == kCdRate)
                    ? rem_cd_samples
                    : std::max<rd::i64>(1, (rem_cd_samples * src_rate + kCdRate - 1) / kCdRate);
            const rd::i64 want_frames =
                std::min<rd::i64>(static_cast<rd::i64>(kHwFramesPerBuf), rem_src_frames);

            const ::u64 dec_t0 = svcGetSystemTick();
            const rd::i64 got_frames =
                hw->worker_stream->read_bulk(src_pos, buf.data_pcm16, want_frames);
            const ::u64 dec_t1 = svcGetSystemTick();
            const double dec_ms =
                static_cast<double>(dec_t1 - dec_t0) * (1000.0 / static_cast<double>(SYSCLOCK_ARM11));

            if (got_frames <= 0) {
                // Reached EOF before sector-padded track boundary.
                LockGuard guard(&hw->lock);
                if (hw->cmd_generation != hw->applied_generation) break;
                if (limit_sample >= cmd_end_sample) {
                    sample_ = cmd_end_sample;
                    current_frame_ = static_cast<rd::i32>(cmd_end_sample / kSector) - 1;
                    hw->reached_end = true;
                } else {
                    sample_ = track_end_sample;
                    ++current_track_;
                    current_frame_ = static_cast<rd::i32>(sample_ / kSector);
                }
                continue;
            }

            bool found_nonzero = false;
            const std::size_t total_i16 =
                static_cast<std::size_t>(got_frames) * static_cast<std::size_t>(channels);
            for (std::size_t k = 0; k < total_i16; k += 16) {
                if (buf.data_pcm16[k] != 0) {
                    found_nonzero = true;
                    break;
                }
            }

            const std::size_t byte_size = total_i16 * sizeof(rd::i16);
            buf.nsamples = static_cast<rd::u32>(got_frames);
            buf.status = NDSP_WBUF_FREE;
            DSP_FlushDataCache(buf.data_pcm16, byte_size);

            {
                LockGuard guard(&hw->lock);
                if (!hw->suspended && dec_ms < 5000.0) {
                    hw->last_decode_ms = (hw->last_decode_ms <= 0.0)
                                             ? dec_ms
                                             : (hw->last_decode_ms * 0.75 + dec_ms * 0.25);
                }
                if (hw->suspended || hw->cmd_generation != hw->applied_generation || !playing_) {
                    break;
                }
                ndspChnWaveBufAdd(hw->channel, &buf);
                hw->next_buf = (hw->next_buf + 1) % kHwBufCount;
                hw->stream_started = true;

                const rd::i64 advance_cd =
                    (src_rate == kCdRate)
                        ? got_frames
                        : std::max<rd::i64>(1, (got_frames * kCdRate + src_rate / 2) / src_rate);
                sample_ = std::min(cmd_end_sample, sample_ + advance_cd);
                mixed_music_frames_ += static_cast<rd::u64>(got_frames);
                if (found_nonzero) nonzero_output_ = true;

                if (sample_ >= cmd_end_sample) {
                    current_frame_ = static_cast<rd::i32>(cmd_end_sample / kSector) - 1;
                    hw->reached_end = true;
                } else {
                    current_frame_ = static_cast<rd::i32>(sample_ / kSector);
                    while (current_track_ < static_cast<rd::i32>(tracks_.size()) &&
                           current_frame_ >=
                               tracks_[static_cast<std::size_t>(current_track_ - 1)].start_frame +
                                   tracks_[static_cast<std::size_t>(current_track_ - 1)].length_frames) {
                        ++current_track_;
                    }
                }
            }
        }

        LightEvent_WaitTimeout(&hw->wake_event, 50'000'000LL);
    }
}

bool CtrCdAudio::probe_media() {
    // Cache after the first scan: Engine::update_menu_music() polls probe_media()
    // while playing, and the 3DS SD card cannot be hot-swapped while running.
    if (probed_) return media_present_;
    probed_ = true;

    media_present_ = false;
    tracks_.clear();
    entries_.clear();
    leadout_frame_ = 0;
    current_frame_ = 0;
    current_track_ = 0;
    playing_ = false;
    stream_.reset();

    if (music_dir_.empty()) return false;

    DIR* dp = opendir(music_dir_.c_str());
    if (!dp) return false;

    struct DirFile {
        std::string name;
        std::string stem_lower;
        int prio = -1;
    };
    std::vector<DirFile> files;
    while (struct dirent* ent = readdir(dp)) {
        const std::string name(ent->d_name);
        if (name == "." || name == "..") continue;
        const std::size_t dot = name.rfind('.');
        if (dot == std::string::npos) continue;
        const int prio = extension_priority(to_lower_ascii(std::string_view(name).substr(dot)));
        if (prio < 0) continue;
        const std::string full = join_path(music_dir_, name);
        struct stat st{};
        if (stat(full.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
        files.push_back(DirFile{name, to_lower_ascii(std::string_view(name).substr(0, dot)), prio});
    }
    closedir(dp);

    std::vector<rd::hal::CdTrackInfo> tracks;
    std::vector<TrackEntry> entries;

    // Virtual Track 1: CD data track (standard 2s lead-in + 2s placeholder).
    constexpr rd::i32 kDataStart = 150;
    constexpr rd::i32 kDataLen = 150;
    tracks.push_back({1, true, rd::hal::CdMsf::from_frames(kDataStart), kDataStart, kDataLen});
    entries.emplace_back();

    rd::i64 cursor = kDataStart + kDataLen;
    for (rd::i32 track = 2; track <= 99; ++track) {
        const DirFile* best = nullptr;
        for (const auto& f : files) {
            if (!matches_track_stem(f.stem_lower, track)) continue;
            if (!best || f.prio < best->prio || (f.prio == best->prio && f.name < best->name)) {
                best = &f;
            }
        }
        if (!best) break;

        TrackEntry entry{};
        entry.path = join_path(music_dir_, best->name);
        entry.is_ogg = (best->prio == 0);

        bool ok = false;
        if (entry.is_ogg) {
            ok = probe_ogg_file(entry.path, entry.sample_rate, entry.channels, entry.total_pcm);
        } else {
            WavInfo wi{};
            ok = probe_wav_file(entry.path, wi);
            if (ok) {
                entry.sample_rate = wi.sample_rate;
                entry.channels = wi.channels;
                entry.total_pcm = wi.total_pcm;
                entry.data_offset = wi.data_offset;
            }
        }
        if (!ok) break;

        const rd::i64 frames_44k =
            (entry.total_pcm * kCdRate + entry.sample_rate - 1) / entry.sample_rate;
        const rd::i64 len_frames = std::max<rd::i64>(1, (frames_44k + kSector - 1) / kSector);
        if (cursor + len_frames > 100 * 60 * 75) break;

        tracks.push_back({track, false, rd::hal::CdMsf::from_frames(static_cast<rd::i32>(cursor)),
                          static_cast<rd::i32>(cursor), static_cast<rd::i32>(len_frames)});
        entries.push_back(std::move(entry));
        cursor += len_frames;
    }

    if (tracks.size() < 2 || !valid_tracks(tracks, static_cast<rd::i32>(cursor))) {
        return false;
    }

    media_present_ = true;
    tracks_ = std::move(tracks);
    entries_ = std::move(entries);
    leadout_frame_ = static_cast<rd::i32>(cursor);
    constexpr rd::hal::CdMsf kIdle{127, 0, 0};
    current_frame_ = kIdle.to_frames();
    current_track_ = 0;
    playing_ = false;
    sample_ = 0;
    end_sample_ = 0;
    phase_ = 0;
    rate_ = 0;
    return true;
}

bool CtrCdAudio::query_track(rd::i32 track, rd::hal::CdTrackInfo& out) const noexcept {
    if (track < 1 || track > track_count()) return false;
    out = tracks_[static_cast<std::size_t>(track - 1)];
    return true;
}

rd::i32 CtrCdAudio::current_frame() const noexcept {
    LockGuard guard(hw_ ? &hw_->lock : nullptr);
    return current_frame_;
}

rd::i32 CtrCdAudio::current_track() const noexcept {
    LockGuard guard(hw_ ? &hw_->lock : nullptr);
    return current_track_;
}

bool CtrCdAudio::is_playing() const noexcept {
    LockGuard guard(hw_ ? &hw_->lock : nullptr);
    return playing_;
}

rd::u64 CtrCdAudio::mixed_music_frames() const noexcept {
    LockGuard guard(hw_ ? &hw_->lock : nullptr);
    return mixed_music_frames_;
}

bool CtrCdAudio::has_nonzero_output() const noexcept {
    LockGuard guard(hw_ ? &hw_->lock : nullptr);
    return nonzero_output_;
}

bool CtrCdAudio::set_audio_enabled(bool enabled) {
    bool signal = false;
    {
        LockGuard guard(hw_ ? &hw_->lock : nullptr);
        if (audio_enabled_ != enabled) {
            audio_enabled_ = enabled;
            if (hw_ && hw_->active) {
                hw_->vol_dirty = true;
                signal = true;
            }
        }
    }
    if (signal) LightEvent_Signal(&hw_->wake_event);
    return true;
}

void CtrCdAudio::set_user_muted(bool muted) {
    bool signal = false;
    {
        LockGuard guard(hw_ ? &hw_->lock : nullptr);
        if (user_muted_ != muted) {
            user_muted_ = muted;
            if (hw_ && hw_->active) {
                hw_->vol_dirty = true;
                signal = true;
            }
        }
    }
    if (signal) LightEvent_Signal(&hw_->wake_event);
}

bool CtrCdAudio::user_muted() const noexcept {
    LockGuard guard(hw_ ? &hw_->lock : nullptr);
    return user_muted_;
}

bool CtrCdAudio::select_track_unlocked(rd::i32 track, std::unique_ptr<Stream>& slot) const {
    rd::hal::CdTrackInfo info{};
    if (!query_track(track, info) || info.is_data) return false;
    if (slot && slot->track == track) return true;

    const std::size_t idx = static_cast<std::size_t>(track - 1);
    if (idx >= entries_.size() || entries_[idx].path.empty()) return false;

    auto next = std::make_unique<Stream>();
    if (!next->open(track, entries_[idx])) {
        log_printf("MUSIC", "ERROR: failed to open track %ld (%s)",
                   static_cast<long>(track), entries_[idx].path.c_str());
        return false;
    }
    log_printf("MUSIC", "opened track %ld (%s, %ldHz %ldch)",
               static_cast<long>(track), entries_[idx].is_ogg ? "OGG" : "WAV",
               static_cast<long>(next->sample_rate), static_cast<long>(next->channels));
    slot = std::move(next);
    return true;
}

bool CtrCdAudio::seek_frame(rd::i32 frame) {
    if (!media_present_ || frame < tracks_.front().start_frame || frame >= leadout_frame_) {
        return false;
    }
    const auto next = std::upper_bound(tracks_.begin(), tracks_.end(), frame,
                                       [](rd::i32 n, const auto& t) { return n < t.start_frame; });
    {
        LockGuard guard(hw_ ? &hw_->lock : nullptr);
        current_track_ = static_cast<rd::i32>(next - tracks_.begin());
        current_frame_ = frame;
        sample_ = static_cast<rd::i64>(frame) * kSector;
        phase_ = 0;
        playing_ = false;
        if (hw_ && hw_->active) ++hw_->cmd_generation;
    }
    if (hw_ && hw_->active) LightEvent_Signal(&hw_->wake_event);
    return true;
}

bool CtrCdAudio::play_range(rd::i32 first, rd::i32 last) {
    if (!media_present_ || first < 0 || last < first || last >= leadout_frame_) return false;
    const auto it = std::find_if(tracks_.begin(), tracks_.end(), [&](const auto& t) {
        return first >= t.start_frame && first < t.start_frame + t.length_frames;
    });
    if (it == tracks_.end() || it->is_data) return false;

    if (hw_ && hw_->active) {
        {
            LockGuard guard(&hw_->lock);
            current_track_ = it->track;
            current_frame_ = first;
            sample_ = static_cast<rd::i64>(first) * kSector;
            end_sample_ = static_cast<rd::i64>(last + 1) * kSector;
            phase_ = 0;
            playing_ = true;
            ++hw_->cmd_generation;
        }
        LightEvent_Signal(&hw_->wake_event);
        log_printf("MUSIC", "play_range trk=%ld (%ld..%ld)",
                   static_cast<long>(it->track), static_cast<long>(first), static_cast<long>(last));
        return true;
    }

    if (!select_track_unlocked(it->track, stream_)) return false;
    seek_frame(first);
    end_sample_ = static_cast<rd::i64>(last + 1) * kSector;
    playing_ = true;
    return true;
}

bool CtrCdAudio::resume() {
    if (!media_present_) return false;
    if (hw_ && hw_->active) {
        {
            LockGuard guard(&hw_->lock);
            if (sample_ >= end_sample_) return false;
            playing_ = true;
            ++hw_->cmd_generation;
        }
        LightEvent_Signal(&hw_->wake_event);
        return true;
    }

    if (sample_ >= end_sample_ || !select_track_unlocked(current_track_, stream_)) return false;
    playing_ = true;
    return true;
}

void CtrCdAudio::stop() {
    {
        LockGuard guard(hw_ ? &hw_->lock : nullptr);
        playing_ = false;
        if (hw_ && hw_->active) ++hw_->cmd_generation;
    }
    if (hw_ && hw_->active) LightEvent_Signal(&hw_->wake_event);
}

bool CtrCdAudio::close() {
    detach_ndsp();
    playing_ = false;
    stream_.reset();
    sample_ = 0;
    end_sample_ = 0;
    phase_ = 0;
    rate_ = 0;
    current_track_ = 0;
    return true;
}

void CtrCdAudio::mix_into(std::span<rd::i16> stereo, rd::u32 rate) {
    // Hardware ndsp Channel 1 + Core 1 thread streams & mixes music directly in DSP hardware.
    if (hw_streaming()) return;

    if (!playing_ || !rate || (stereo.size() & 1u) != 0 || current_track_ < 1 ||
        static_cast<std::size_t>(current_track_) > tracks_.size()) {
        return;
    }

    if (rate_ != rate) {
        phase_ = rate_ ? static_cast<rd::u32>((static_cast<rd::u64>(phase_) * rate) / rate_) : 0u;
        rate_ = rate;
    }

    for (std::size_t i = 0; i < stereo.size(); i += 2) {
        const auto& track = tracks_[static_cast<std::size_t>(current_track_ - 1)];
        const rd::i64 offset = sample_ - static_cast<rd::i64>(track.start_frame) * kSector;

        if (stream_ && audio_enabled_ && !user_muted_) {
            std::array<rd::i16, 2> a{}, b{};
            if (stream_->sample_rate == kCdRate && rate == kCdRate && phase_ == 0) {
                if (!stream_->read(offset, a)) {
                    playing_ = false;
                    stream_.reset();
                    return;
                }
                stereo[i + 0] = static_cast<rd::i16>(
                    std::clamp<rd::i32>(static_cast<rd::i32>(stereo[i + 0]) + a[0], -32768, 32767));
                stereo[i + 1] = static_cast<rd::i16>(
                    std::clamp<rd::i32>(static_cast<rd::i32>(stereo[i + 1]) + a[1], -32768, 32767));
            } else if (stream_->sample_rate == kCdRate && rate == 22050 && phase_ == 0) {
                if (!stream_->read(offset, a) || !stream_->read(offset + 1, b)) {
                    playing_ = false;
                    stream_.reset();
                    return;
                }
                const rd::i32 l = (static_cast<rd::i32>(a[0]) + static_cast<rd::i32>(b[0])) >> 1;
                const rd::i32 r = (static_cast<rd::i32>(a[1]) + static_cast<rd::i32>(b[1])) >> 1;
                stereo[i + 0] = static_cast<rd::i16>(
                    std::clamp<rd::i32>(static_cast<rd::i32>(stereo[i + 0]) + l, -32768, 32767));
                stereo[i + 1] = static_cast<rd::i16>(
                    std::clamp<rd::i32>(static_cast<rd::i32>(stereo[i + 1]) + r, -32768, 32767));
            } else if (stream_->sample_rate == kCdRate) {
                if (!stream_->read(offset, a) || (phase_ && !stream_->read(offset + 1, b))) {
                    playing_ = false;
                    stream_.reset();
                    return;
                }
                for (int c = 0; c < 2; ++c) {
                    const rd::i64 val = (static_cast<rd::i64>(a[c]) * (rate - phase_) +
                                         static_cast<rd::i64>(b[c]) * phase_) /
                                        rate;
                    stereo[i + c] = static_cast<rd::i16>(
                        std::clamp<rd::i64>(stereo[i + c] + val, -32768, 32767));
                }
            } else {
                const double cd_pos =
                    static_cast<double>(offset) + static_cast<double>(phase_) / static_cast<double>(rate);
                const double src_pos =
                    cd_pos * static_cast<double>(stream_->sample_rate) / static_cast<double>(kCdRate);
                const rd::i64 s0 = static_cast<rd::i64>(src_pos);
                const double frac = src_pos - static_cast<double>(s0);
                if (!stream_->read(s0, a) || (frac > 0.0 && !stream_->read(s0 + 1, b))) {
                    playing_ = false;
                    stream_.reset();
                    return;
                }
                for (int c = 0; c < 2; ++c) {
                    const rd::i64 val = static_cast<rd::i64>(
                        static_cast<double>(a[c]) * (1.0 - frac) + static_cast<double>(b[c]) * frac);
                    stereo[i + c] = static_cast<rd::i16>(
                        std::clamp<rd::i64>(stereo[i + c] + val, -32768, 32767));
                }
            }
            if ((a[0] | a[1] | b[0] | b[1]) != 0) {
                nonzero_output_ = true;
            }
            ++mixed_music_frames_;
        }

        const rd::u64 next = static_cast<rd::u64>(phase_) + static_cast<rd::u64>(kCdRate);
        sample_ += static_cast<rd::i64>(next / rate);
        phase_ = static_cast<rd::u32>(next % rate);

        if (sample_ >= end_sample_) {
            sample_ = end_sample_;
            current_frame_ = static_cast<rd::i32>(end_sample_ / kSector) - 1;
            playing_ = false;
            return;
        }
        current_frame_ = static_cast<rd::i32>(sample_ / kSector);
        while (current_frame_ >=
               tracks_[static_cast<std::size_t>(current_track_ - 1)].start_frame +
                   tracks_[static_cast<std::size_t>(current_track_ - 1)].length_frames) {
            if (!select_track_unlocked(current_track_ + 1, stream_)) {
                playing_ = false;
                return;
            }
            ++current_track_;
        }
    }
}

} // namespace rd::ctr
