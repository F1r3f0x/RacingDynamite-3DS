#include "backend/ctr_audio.hpp"
#include "backend/ctr_cd_audio_stream.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>

using namespace rd::ctr::cd_audio;

namespace {
void check(bool ok, const char* message) {
    if (!ok) {
        std::fprintf(stderr, "audio stream failure: %s\n", message);
        std::exit(1);
    }
}

bool probe(std::span<const rd::u8> bytes, WavInfo& result) {
    auto* fp = std::tmpfile();
    check(fp != nullptr, "creating WAV fixture");
    check(std::fwrite(bytes.data(), 1, bytes.size(), fp) == bytes.size(), "writing WAV fixture");
    const bool ok = probe_wav(fp, result);
    std::fclose(fp);
    return ok;
}

void test_wav() {
    // The odd JUNK chunk requires one pad byte. Its 32-bit length sits at 16.
    constexpr std::array<rd::u8, 58> wav{
        'R','I','F','F', 50,0,0,0, 'W','A','V','E',
        'J','U','N','K', 1,0,0,0, 11,0,
        'f','m','t',' ', 16,0,0,0, 1,0, 2,0, 0x80,0xbb,0,0, 0,0xee,2,0, 4,0, 16,0,
        'd','a','t','a', 4,0,0,0, 0,0,0,0,
    };
    WavInfo info;
    check(probe(wav, info) && info.channels == 2 && info.sample_rate == 48000 &&
              info.data_offset == 54 && info.total_pcm == 1, "valid stereo PCM with padding");
    auto bad = wav;
    std::fill_n(bad.begin() + 16, 4, 0xff);
    bad[16] = 0xf8; // Header + 0xfffffff8 wraps back to itself in 32-bit arithmetic.
    check(!probe(bad, info), "wrapping chunk size");
    bad = wav;
    bad[4] = 49;
    check(!probe(bad, info), "chunk outside RIFF");
    check(!probe(std::span{wav}.first(57), info), "truncated file");
    bad = wav;
    bad[50] = 2;
    check(!probe(bad, info), "partial PCM frame");
    bad = wav;
    bad[37] = 0xff;
    check(!probe(bad, info), "unrepresentable sample rate");
}

void test_cursor(rd::i32 rate) {
    constexpr rd::i64 start = 300 * 588;
    constexpr rd::i64 limit = start + 10 * kCdRate;
    PcmCursor cursor;
    cursor.seek(start, start, limit, rate);
    check(cursor.end == 10 * rate, "native length");
    rd::i64 cd = start;
    // Cross the four-block prefill and many ring wraps, including a short final read.
    for (rd::i64 expected = 0; expected < cursor.end; expected += 4096) {
        check(cursor.pos == expected, "consecutive native frame positions");
        cd = cursor.advance(std::min<rd::i64>(4096, cursor.end - expected));
        check(cd == start + cursor.pos * kCdRate / rate, "absolute transport position");
    }
    check(cd == limit, "end of range");
    cursor.seek(start, start + 588, start + 2 * 588, rate);
    check(cursor.pos == (rate + 74) / 75 && cursor.end == (rate * 2 + 74) / 75, "one-sector seek");
    const auto next = cursor.end;
    cursor.seek(start, start + 2 * 588, start + 3 * 588, rate);
    check(cursor.pos == next, "adjacent sectors share a boundary");
}
void test_discard_slot() {
    using rd::ctr::AudioBufState;
    using rd::ctr::next_audio_slot_after_discard;
    constexpr AudioBufState F = AudioBufState::free;
    constexpr AudioBufState Q = AudioBufState::queued;
    constexpr AudioBufState P = AudioBufState::playing;
    constexpr AudioBufState D = AudioBufState::done;

    // 4 queued with oldest playing: next_buf is 4 (one past newest), playing is 0 -> advance to 1.
    const std::array<AudioBufState, 6> playing0{P, Q, Q, Q, F, F};
    check(next_audio_slot_after_discard(playing0, 4) == 1, "playing slot at 0");

    // Wrapped ring: playing at 5, queued at 0..2, next_buf at 3 -> advance to 0.
    const std::array<AudioBufState, 6> wrapped{Q, Q, Q, D, F, P};
    check(next_audio_slot_after_discard(wrapped, 3) == 0, "wrapped playing slot at 5");

    // No active playing slot, oldest queued at 4 -> advance to 5.
    const std::array<AudioBufState, 6> queued_only{Q, D, F, F, Q, Q};
    check(next_audio_slot_after_discard(queued_only, 2) == 5, "oldest queued slot");

    // Idle ring (all free/done) -> advance from start + 1 mod n.
    const std::array<AudioBufState, 6> idle{D, D, F, F, D, D};
    check(next_audio_slot_after_discard(idle, 5) == 0, "idle ring wrap");

    // Empty span returns 0 safely.
    check(next_audio_slot_after_discard({}, 3) == 0, "empty span");
}
} // namespace

int main() {
    test_wav();
    test_discard_slot();
    for (int rate : {22050, 32000, 44100, 48000}) test_cursor(rate);
}
