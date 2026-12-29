#ifndef RD_CTR_CD_AUDIO_STREAM_HPP
#define RD_CTR_CD_AUDIO_STREAM_HPP

#include <rd/core/types.hpp>

#include <cstdio>
#include <cstring>
#include <limits>

namespace rd::ctr::cd_audio {

constexpr rd::i64 kCdRate = 44100;

// CD transport positions use 44.1 kHz ticks. Convert the requested range once,
// then advance by the exact number of native frames returned by the decoder.
struct PcmCursor {
    rd::i64 pos = 0;
    rd::i64 end = 0;
    rd::i64 track_start = 0;
    rd::i64 rate = 0;

    void seek(rd::i64 start_cd, rd::i64 first_cd, rd::i64 end_cd, rd::i32 sample_rate) {
        track_start = start_cd;
        rate = sample_rate;
        // Half-open ranges use the first frame at or after each CD boundary.
        pos = ((first_cd - start_cd) * rate + kCdRate - 1) / kCdRate;
        end = ((end_cd - start_cd) * rate + kCdRate - 1) / kCdRate;
    }

    rd::i64 advance(rd::i64 frames) {
        pos += frames;
        return track_start + (rate == kCdRate ? pos : pos * kCdRate / rate);
    }
};

struct WavInfo {
    rd::i32 sample_rate = 0;
    rd::i32 channels = 0;
    rd::i64 total_pcm = 0;
    rd::i64 data_offset = 0;
};

inline bool probe_wav(std::FILE* fp, WavInfo& out) {
    if (std::fseek(fp, 0, SEEK_END) != 0) return false;
    const long file_size = std::ftell(fp);
    if (file_size < 12 || std::fseek(fp, 0, SEEK_SET) != 0) return false;

    rd::u8 header[12]{};
    if (std::fread(header, 1, sizeof(header), fp) != sizeof(header) ||
        std::memcmp(header, "RIFF", 4) != 0 || std::memcmp(header + 8, "WAVE", 4) != 0) {
        return false;
    }
    rd::u32 riff_size = 0;
    rd::BinaryReader riff(header);
    riff.seek(4);
    riff.read_u32_le(riff_size);
    const rd::i64 end = 8LL + riff_size;
    // newlib fseek takes signed 32-bit offsets on 3DS. Check the entire
    // container, including all future PCM seeks, before narrowing positions.
    if (end > file_size || end > std::numeric_limits<rd::i32>::max()) return false;

    rd::u16 channels = 0;
    rd::u32 sample_rate = 0;
    rd::i64 data_offset = 0;
    rd::i64 data_size = 0;
    rd::i64 pos = 12;
    while (pos + 8 <= end) {
        rd::u8 chunk[8]{};
        if (std::fseek(fp, static_cast<long>(pos), SEEK_SET) != 0 ||
            std::fread(chunk, 1, sizeof(chunk), fp) != sizeof(chunk)) return false;
        rd::u32 size = 0;
        rd::BinaryReader reader(chunk);
        reader.seek(4);
        reader.read_u32_le(size);
        const rd::i64 start = pos + 8;
        // Always skip at least the header, including for zero-sized chunks.
        pos = start + size + (size & 1u);
        if (pos > end) return false;

        if (std::memcmp(chunk, "fmt ", 4) == 0) {
            rd::u8 fmt[16]{};
            if (size < sizeof(fmt) || std::fread(fmt, 1, sizeof(fmt), fp) != sizeof(fmt)) {
                return false;
            }
            rd::u16 encoding = 0, bits = 0, alignment = 0;
            rd::BinaryReader format(fmt);
            format.read_u16_le(encoding);
            format.read_u16_le(channels);
            format.read_u32_le(sample_rate);
            format.skip(4);
            format.read_u16_le(alignment);
            format.read_u16_le(bits);
            if (encoding != 1 || bits != 16 || (channels != 1 && channels != 2) ||
                alignment != channels * 2 || !sample_rate ||
                sample_rate > std::numeric_limits<rd::i32>::max()) return false;
        } else if (std::memcmp(chunk, "data", 4) == 0) {
            data_offset = start;
            data_size = size;
        }
        if (channels && data_offset) {
            const int frame_bytes = channels * 2;
            if (!data_size || data_size % frame_bytes != 0) return false;
            out = {static_cast<rd::i32>(sample_rate), channels, data_size / frame_bytes, data_offset};
            return true;
        }
    }
    return false;
}

} // namespace rd::ctr::cd_audio

#endif // RD_CTR_CD_AUDIO_STREAM_HPP
