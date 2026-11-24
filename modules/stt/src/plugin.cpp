// plugin.cpp — the speech-to-text audio plugin (stt.audioplug.elf): the
// conformer-stt-s3 engine (src/tlib, src/tlib_ops, src/conformer) fed with
// push-to-talk audio from the microphone, or with a WAV file, through the
// firmware's audio plugin ABI (src/audio/audio_plugin_abi.h).
//
// App commands (_audio_plug_write):
//   model <path>  open the model file and load its resident tensors; the
//                 custom words are dropped (send words again)
//   words <path>  the custom words become those of this word file (words.h),
//                 their table in the part of the resident blocks the model
//                 leaves free; the reply is "S:words <n>, table <used> of
//                 <size> bytes", with " (<k> left out)" after <n> when lines
//                 of the file were left out
//   start         begin taking audio from the open mic session (key down)
//   stop          stop taking audio; what is left is transcribed (key up)
//   cancel        drop the audio not transcribed yet, end the pass running
//   file <path>   transcribe a 16 kHz mono 16-bit PCM WAV file
// While a listen or a file runs, only stop and cancel are taken; any other
// command gets "E:busy".
// Results (_audio_plug_read):
//   R             the model is loaded
//   T:<text>      one clip's text (it starts with a space when its first
//                 token does)
//   S:<line>      timing and memory figures for the step before
//   C             a listen's capture has ended (after stop or cancel): the
//                 plugin reads the microphone no more, so the app may close
//                 its session while the transcription goes on
//   D             a listen (after stop or cancel) or a file has ended
//   E:<message>   an error
//
// Clips: audio becomes 360 ms chunks; the front end (mel + pre-encode) runs
// as each chunk completes. A clip ends at the key release, at the end of a
// file, or at 11 chunks (3.96 s, plan D8): when a 12th chunk is ready, the
// clip is cut at its quietest chunk from the 7th on. That chunk ends this
// clip and starts the next one too (the overlap); this clip's text keeps
// the tokens of the overlap's first half, the next clip's text those of its
// second half, and a word that both clips (or neither) put on their side is
// matched by its token id, so a word at the cut comes out once. A custom
// word (words.h) that begins before the overlap and reaches into it is
// written by this clip, and the next clip does not look for it again; one
// that begins in the overlap is left to the next clip, which sees all of
// the overlap and what follows, and this clip's text ends where that word
// begins when that is before the overlap's middle. A clip after a cut is
// skipped as silence when the cut found a pause (the overlap is no louder
// than a quarter of the loudest chunk of the listen or file) and its chunks
// past the overlap are all no louder than 1.5x the overlap, unless a custom
// word was left to it. A listen or file of fewer than 2 chunks is not
// transcribed.
//
// Timing: commands and the microphone's audio are taken after each block of
// a tiled matrix multiply (port.h stt_tile_done), after each layer and
// between chunks; a stop ends the capture when it is taken, and the audio up
// to that moment is in the clip. At the same points the worker sleeps 1 ms
// every 100 ms (Poll).
//
// Memory: the tile and the resident tensors' blocks are the plugin's from
// load to unload (audioplug_ops.needs), and the custom words' table takes
// what the tensors leave free of the resident blocks. The tensor heap and
// the audio FIFO are taken from the firmware when a listen or a file starts
// and returned when it ends (TakeWork, ReleaseWork); the engine object lives
// as long, because its front end keeps tensors in the heap.

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <new>
#include <utility>

#include "../../../src/audio/audio_plugin_abi.h"

#include <config.h>
#include <port.h>
#include <profile.h>
#include <tlib_heap.h>
#include <tlib_flash.h>
#include <tlib_ops.h>
#include <conformer.h>
#include <conformer_preprocessing.h>
#include <conformer_pre_encode.h>
#include <conformer_tokenizer.h>
#include <conformer_tensor_ids.h>
#include <words.h>

namespace
{
    // Internal block: the tile, then the bias rows.
    constexpr uint32_t kInternalBytes{kTileBytes + kBiasTileBytes};

    const AudioPlugHostApi *g_api = nullptr;
    uint8_t *g_internal = nullptr;
    uint8_t *g_resident = nullptr;
    uint8_t *g_resident_b = nullptr;   // the second resident block (kResidentBBytes), or nullptr
    uint8_t *g_work = nullptr;         // the tensor heap's block: nullptr outside a listen or a file
    int16_t *g_fifo = nullptr;         // the audio FIFO's block: nullptr outside a listen or a file

    // Audio FIFO (samples): the mic pump and the file reader write, the front
    // end reads. Worker task only.
    uint32_t g_fifo_head = 0;    // next sample to read
    uint32_t g_fifo_count = 0;
    uint32_t g_fifo_lost = 0;    // samples the full FIFO could not take

    int g_model = -1;                    // model file handle
    uint32_t g_model_pos = 0xFFFFFFFFu;  // its read position, unknown = all ones
    uint32_t g_read_bytes = 0;           // model bytes read since the last reset
    uint32_t g_read_ms = 0;

    enum class State : uint8_t
    {
        NoModel,
        Loading,
        Idle,
        Listening,
        File
    };

    // Written by the worker, read by stt_status() on the Lua task.
    volatile State g_state = State::NoModel;
    volatile bool g_transcribing = false;
    volatile uint32_t g_taken_samples = 0;   // audio taken in the current listen/file
    volatile uint32_t g_clip_chunks = 0;     // the clip being transcribed

    // Worker task only.
    bool g_capturing = false;      // the mic pump runs (start .. stop)
    bool g_stop_pending = false;   // stop taken: finish the rest
    bool g_cancel = false;         // cancel taken: drop the rest, end the pass
    uint32_t g_session_chunks = 0; // chunks through the front end this listen/file
    uint32_t g_session_peak = 0;   // the loudest chunk (mean |sample|) of this listen/file
    uint32_t g_mic_dropped0 = 0;   // the mic ring's drop count at start
    uint32_t g_mic_dropped = 0;    // samples the ring dropped from start to the end of capture

    char g_cmd[AUDIOPLUG_CMD_MAX + 1];        // worker loop's command
    char g_poll_cmd[AUDIOPLUG_CMD_MAX + 1];   // a command taken mid-session
    char g_text[AUDIOPLUG_RESULT_MAX + 1];    // "T:" + a clip's text
    int16_t g_scratch[256];                   // mic audio that is dropped

    constexpr uint32_t kNoToken = 0xFFFFFFFFu;
    constexpr uint16_t kNoFrame = 0xFFFFu;

    struct Engine
    {
        conformer::Preprocessor pre;
        tlib::Tensor<float> chunks[kMaxChunks];   // pre-encoded chunks not transcribed yet
        uint32_t energy[kMaxChunks];              // mean |sample| of each
        uint8_t count = 0;
        bool overlap = false;                     // chunks[0] is the last cut's chunk
        // The last cut's chunk as the clip before it decoded it (CTC token
        // ids, kNoToken = none): its last emission in the part of the chunk
        // its text kept (the first half, or less: carry_held) and its first
        // emission in the rest (left to this clip).
        uint32_t carry_kept = kNoToken;
        uint32_t carry_next = kNoToken;
        // Custom words (words.h) at the last cut, for the clip after it
        // (kNoFrame = none). carry_word_last: the last frame of the cut's
        // chunk that a word the clip before wrote reaches to (a word that
        // began before the chunk). carry_held: the frame of the chunk where
        // a word begins that the clip before left to this clip; the clip
        // before ended its text there, or at the chunk's middle when the
        // word begins after it.
        uint16_t carry_word_last = kNoFrame;
        uint16_t carry_held = kNoFrame;
    };
    // Custom words Transcribe takes from words::Spot per clip.
    constexpr uint32_t kMaxPlaced = 8;
    alignas(Engine) uint8_t g_engine_mem[sizeof(Engine)];
    Engine *g_engine = nullptr;

    // CTC: frame f emits its token when the token is not blank and differs
    // from frame f - 1 (a clip's frame 0 emits any non-blank token).
    bool Emits(const uint32_t *tok, const uint32_t f)
    {
        return tok[f] != conformer::kBlankToken && (f == 0 || tok[f] != tok[f - 1]);
    }

    bool IsTile(const void *p)
    {
        const uint8_t *b = static_cast<const uint8_t *>(p);
        return b >= g_internal && b < g_internal + kInternalBytes;
    }

    void Publish(const char *s)
    {
        const uint32_t n = static_cast<uint32_t>(strlen(s));
        if (!g_api->publish(s, n > AUDIOPLUG_RESULT_MAX ? AUDIOPLUG_RESULT_MAX : n))
        {
            stt_log("result queue full, dropped: %.60s", s);
        }
    }

    void PublishF(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
    void PublishF(const char *fmt, ...)
    {
        char line[200];
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(line, sizeof(line), fmt, ap);
        va_end(ap);
        Publish(line);
    }

    bool Aborted(void)
    {
        return g_cancel || g_api->should_stop();
    }

    // ── Audio FIFO ───────────────────────────────────────────────────────────

    // Drain the mic session's ring into the FIFO.
    void PumpMic(void)
    {
        if (!g_capturing)
        {
            return;
        }
        for (;;)
        {
            const uint32_t space = kAudioFifoSamples - g_fifo_count;
            if (space == 0)
            {
                const size_t n = g_api->mic_read(g_scratch, sizeof(g_scratch) / sizeof(g_scratch[0]));
                if (n == 0)
                {
                    break;
                }
                g_fifo_lost += static_cast<uint32_t>(n);
                continue;
            }
            const uint32_t tail = (g_fifo_head + g_fifo_count) % kAudioFifoSamples;
            const uint32_t run = (kAudioFifoSamples - tail < space) ? (kAudioFifoSamples - tail) : space;
            const size_t n = g_api->mic_read(g_fifo + tail, run);
            if (n == 0)
            {
                break;
            }
            g_fifo_count += static_cast<uint32_t>(n);
            g_taken_samples += static_cast<uint32_t>(n);
        }
    }

    void ClearAudio(void)
    {
        g_fifo_head = 0;
        g_fifo_count = 0;
        g_fifo_lost = 0;
        if (g_engine)
        {
            for (uint8_t i = 0; i < g_engine->count; i++)
            {
                g_engine->chunks[i] = tlib::Tensor<float>();
            }
            g_engine->count = 0;
            g_engine->overlap = false;
            g_engine->carry_kept = kNoToken;
            g_engine->carry_next = kNoToken;
            g_engine->carry_word_last = kNoFrame;
            g_engine->carry_held = kNoFrame;
        }
    }

    // ── Working memory ───────────────────────────────────────────────────────

    // The end of a listen or a file: the engine's tensors go back to the
    // heap, then the heap's and the FIFO's blocks to the firmware. An
    // allocation after this fails in tlib::heap (a heap of 0 bytes).
    void ReleaseWork(void)
    {
        if (g_engine != nullptr)
        {
            g_engine->~Engine();
            g_engine = nullptr;
        }
        tlib::heap::Initialize(nullptr, 0);
        if (g_fifo != nullptr)
        {
            g_api->psram_free(g_fifo);
            g_fifo = nullptr;
        }
        if (g_work != nullptr)
        {
            g_api->psram_free(g_work);
            g_work = nullptr;
        }
    }

    // The start of a listen or a file: the heap's and the FIFO's blocks from
    // the firmware, then the engine (its front end allocates in the heap).
    // false, with an E: result, when the firmware has no block that large.
    bool TakeWork(void)
    {
        const uint32_t fifo_bytes = kAudioFifoSamples * sizeof(int16_t);
        g_work = static_cast<uint8_t *>(g_api->psram_alloc(kWorkHeapBytes));
        if (g_work != nullptr)
        {
            g_fifo = static_cast<int16_t *>(g_api->psram_alloc(fifo_bytes));
        }
        if (g_work == nullptr || g_fifo == nullptr)
        {
            const uint32_t need = (g_work == nullptr) ? kWorkHeapBytes : fifo_bytes;
            PublishF("E:not enough memory: it needs %u KB of PSRAM in one block, the largest free block is %u KB",
                     static_cast<unsigned>(need / 1024), static_cast<unsigned>(g_api->psram_largest() / 1024));
            ReleaseWork();
            return false;
        }
        tlib::heap::Initialize(g_work, kWorkHeapBytes);
        g_engine = new (g_engine_mem) Engine();
        return true;
    }

    // One chunk from the FIFO (zero-padded when it holds less) through the
    // front end into the engine. Needs g_fifo_count > 0 and a free slot.
    void FrontEndChunk(void)
    {
        tlib::Tensor<int16_t> pcm({kChunkSize}, false, 0);
        int16_t *d = pcm.Data();
        const uint32_t take = g_fifo_count < kChunkSize ? g_fifo_count : kChunkSize;
        const uint32_t first = (kAudioFifoSamples - g_fifo_head < take) ? (kAudioFifoSamples - g_fifo_head) : take;
        memcpy(d, g_fifo + g_fifo_head, first * sizeof(int16_t));
        if (take > first)
        {
            memcpy(d + first, g_fifo, (take - first) * sizeof(int16_t));
        }
        if (take < kChunkSize)
        {
            memset(d + take, 0, (kChunkSize - take) * sizeof(int16_t));
        }
        g_fifo_head = (g_fifo_head + take) % kAudioFifoSamples;
        g_fifo_count -= take;

        uint32_t sum = 0;
        for (uint32_t i = 0; i < kChunkSize; i++)
        {
            sum += static_cast<uint32_t>(d[i] < 0 ? -d[i] : d[i]);
        }

        const uint8_t at = g_engine->count;
        g_engine->chunks[at] = conformer::PreEncode(g_engine->pre.Forward(pcm, kChunkSize));
        g_engine->energy[at] = sum / kChunkSize;
        if (g_engine->energy[at] > g_session_peak)
        {
            g_session_peak = g_engine->energy[at];
        }
        g_engine->count++;
        g_session_chunks++;
    }

    // ── Commands taken mid-session ───────────────────────────────────────────

    // The end of a listen's capture: the ring's last audio, and its drops
    // while the capture ran (after this nobody reads the ring).
    void EndCapture(void)
    {
        PumpMic();
        g_capturing = false;
        g_mic_dropped = g_api->mic_dropped() - g_mic_dropped0;
        Publish("C");
    }

    void CmdStop(void)
    {
        if (g_state == State::Idle || g_state == State::NoModel)
        {
            Publish("D");   // nothing was listening
            return;
        }
        if (g_capturing)
        {
            EndCapture();
            g_stop_pending = true;
        }
    }

    void CmdCancel(void)
    {
        if (g_state == State::Idle || g_state == State::NoModel)
        {
            Publish("D");
            return;
        }
        if (g_capturing)
        {
            EndCapture();
        }
        g_stop_pending = false;
        g_cancel = true;
    }

    void PollCommands(void)
    {
        uint32_t n;
        while ((n = g_api->command(g_poll_cmd, AUDIOPLUG_CMD_MAX)) != 0)
        {
            g_poll_cmd[n] = 0;
            if (strcmp(g_poll_cmd, "stop") == 0)
            {
                CmdStop();
            }
            else if (strcmp(g_poll_cmd, "cancel") == 0)
            {
                CmdCancel();
            }
            else
            {
                PublishF("E:busy: %.60s", g_poll_cmd);
            }
        }
    }

    // The worker sleeps 1 ms when this long has passed since its last sleep:
    // core 1's idle task gets its turn, which the P4's task watchdog checks
    // every 5 s. A pass with the model resident (STT_MODEL_RESIDENT) waits
    // on nothing, and a clip's pass with its front end can run past 5 s.
    constexpr uint32_t kSleepEveryMs = 100;
    uint32_t g_slept_ms = 0;

    // Between layers, tiles and chunks: take the mic's audio and the app's
    // commands, and sleep 1 ms every kSleepEveryMs.
    void Poll(void)
    {
        PumpMic();
        PollCommands();
        if (g_api->ticks_ms() - g_slept_ms >= kSleepEveryMs)
        {
            g_api->delay_ms(1);
            g_slept_ms = g_api->ticks_ms();
        }
    }

    // ── Transcription ────────────────────────────────────────────────────────

    // Drop the first n chunks; the later ones move to the front. keep_last:
    // chunk n - 1 stays, as the next clip's first chunk (the overlap).
    void ShiftChunks(const uint8_t n, const bool keep_last)
    {
        const uint8_t drop = keep_last ? static_cast<uint8_t>(n - 1) : n;
        for (uint8_t i = 0; i < drop; i++)
        {
            g_engine->chunks[i] = tlib::Tensor<float>();
        }
        for (uint8_t i = drop; i < g_engine->count; i++)
        {
            g_engine->chunks[i - drop] = std::move(g_engine->chunks[i]);
            g_engine->energy[i - drop] = g_engine->energy[i];
        }
        g_engine->count = static_cast<uint8_t>(g_engine->count - drop);
        g_engine->overlap = keep_last;
    }

    // The text of the frames [first, end) of a clip's tokens, as
    // conformer::Decode writes it (a token repeated from the frame before is
    // not written again), with a custom word's token (words.h) written as a
    // space and the word's text. Returns the text's length in bytes.
    size_t DecodeClip(const uint32_t *tok, const uint32_t first, const uint32_t end, char *buffer, const size_t cap)
    {
        size_t len = 0;
        buffer[0] = 0;
        uint32_t prev = first > 0 ? tok[first - 1] : conformer::kBlankToken;
        for (uint32_t i = first; i < end; i++)
        {
            const uint32_t t = tok[i];
            if (t != conformer::kBlankToken && t != prev)
            {
                const bool word = t > conformer::kBlankToken;
                const char *text = word ? words::Text(t) : conformer::Piece(t);
                if (text != nullptr)
                {
                    const size_t n = strlen(text) + (word ? 1 : 0);
                    if (len + n >= cap)
                    {
                        break;
                    }
                    if (word)
                    {
                        buffer[len++] = ' ';
                    }
                    memcpy(buffer + len, text, strlen(text) + 1);
                    len += strlen(text);
                }
            }
            prev = t;
        }
        return len;
    }

    // Transcribe the first n chunks as one clip. at_cut: the clip ends at a
    // cut, so its last chunk also starts the next clip (the overlap). false
    // when the pass was ended (cancel or unload).
    bool Transcribe(const uint8_t n, const bool at_cut)
    {
        const bool overlap_front = g_engine->overlap;
        if (overlap_front)
        {
            // A clip after a cut is silence when the cut found a pause (its
            // chunk, the overlap, is no louder than a quarter of the loudest
            // chunk of the listen or file) and nothing past the overlap is
            // louder than 1.5x that pause. A cut in the middle of speech is
            // no pause: the clip after it is transcribed. A clip the one
            // before left a custom word to (carry_held) is not skipped.
            uint32_t loudest = 0;
            for (uint8_t i = 1; i < n; i++)
            {
                if (g_engine->energy[i] > loudest)
                {
                    loudest = g_engine->energy[i];
                }
            }
            if (g_engine->carry_held == kNoFrame && g_engine->energy[0] * 4 <= g_session_peak &&
                loudest * 2 <= g_engine->energy[0] * 3)
            {
                PublishF("S:skipped a quiet clip of %u ms",
                         static_cast<unsigned>(n * kChunkSize * 1000U / kSamplingRate));
                ShiftChunks(n, at_cut);
                g_engine->carry_kept = kNoToken;
                g_engine->carry_next = kNoToken;
                g_engine->carry_word_last = kNoFrame;
                return true;
            }
        }

        g_clip_chunks = n;
        g_transcribing = true;
        const uint32_t t0 = g_api->ticks_ms();
        g_read_bytes = 0;
        g_read_ms = 0;
        tlib::heap::ResetMaxUsage();

        const uint32_t frames_per_chunk = g_engine->chunks[0].Shape(0);
        const tlib::Tensor<float> x = tlib::ops::cat(g_engine->chunks, n);
        ShiftChunks(n, at_cut);

        const tlib::Tensor<float> logits = conformer::Forward(x);
        g_transcribing = false;
        if (logits.Dim() == 0)
        {
            return false;   // ended mid-pass
        }
        tlib::Tensor<uint32_t> tokens = tlib::ops::argmax(logits);
        const uint32_t frames = frames_per_chunk * n;
        assert(tokens.Numel() == frames);
        uint32_t *tok = tokens.Data();
        const uint32_t half = frames_per_chunk / 2;

        // The cut chunk's first frame, when this clip ends at a cut.
        const uint32_t o0 = frames_per_chunk * (n - 1);
        // The frame of this clip's first chunk where a custom word begins
        // that the clip before left to this clip (frames = none), and where
        // the clip before ended its text in that chunk.
        const uint32_t left_at =
            (overlap_front && g_engine->carry_held != kNoFrame) ? g_engine->carry_held : frames;
        const uint32_t split = left_at < half ? left_at : half;

        // Custom words (words.h). The frames of this clip's first chunk that
        // a word the clip before wrote reaches to become blank, and after
        // them the pieces that continue a word (no leading space), up to the
        // next word or the word left to this clip: the clip before wrote all
        // of that word. At a cut, a word that begins in the cut chunk is
        // held (words::Spot) for the next clip, which sees all of that chunk
        // and what follows it.
        uint32_t spot_from = 0;
        if (overlap_front && g_engine->carry_word_last != kNoFrame)
        {
            uint32_t f = 0;
            for (; f <= g_engine->carry_word_last && f < frames; f++)
            {
                tok[f] = conformer::kBlankToken;
            }
            while (f < left_at && (tok[f] == conformer::kBlankToken || conformer::Piece(tok[f])[0] != ' '))
            {
                tok[f] = conformer::kBlankToken;
                f++;
            }
            spot_from = f;
        }
        g_engine->carry_word_last = kNoFrame;
        g_engine->carry_held = kNoFrame;
        words::Placed placed[kMaxPlaced];
        uint32_t held = frames;
        const uint32_t n_placed = words::Spot(logits.DataImm(), frames, logits.Shape(1), tok, spot_from,
                                              at_cut ? o0 : frames, placed, kMaxPlaced, &held);

        // An overlap chunk is divided at `split`: its middle, or the frame
        // before it where a custom word begins that the clip it ends left to
        // the clip it starts. The frames before `split` belong to the clip
        // the chunk ends, the others to the clip it starts. The two clips
        // see the chunk with different context, so a word near the split can
        // fall on the same side in both (twice) or on neither (lost): the
        // token ids decide.
        uint32_t first = 0;
        if (overlap_front)
        {
            first = split;
            uint32_t b1_last = kNoToken, b1_frame = 0;   // last emission in [0, split)
            for (uint32_t f = 0; f < split; f++)
            {
                if (Emits(tok, f))
                {
                    b1_last = tok[f];
                    b1_frame = f;
                }
            }
            uint32_t b2_frame = frames_per_chunk;        // first emission in [split, chunk)
            for (uint32_t f = split; f < frames_per_chunk; f++)
            {
                if (Emits(tok, f))
                {
                    b2_frame = f;
                    break;
                }
            }
            if (b1_last != kNoToken && b1_last == g_engine->carry_next)
            {
                first = b1_frame;   // the clip before left this word to us: keep it
            }
            else if (b2_frame < frames_per_chunk && tok[b2_frame] == g_engine->carry_kept)
            {
                first = b2_frame;   // the clip before kept this word: skip its run
                while (first < frames_per_chunk && tok[first] == tok[b2_frame])
                {
                    first++;
                }
            }
            // A custom word this clip took that begins before `first` and
            // runs past it is written by this clip: the clip before saw only
            // its start, and wrote what its own tokens spelled there.
            for (uint32_t i = 0; i < n_placed; i++)
            {
                if (placed[i].first < first && placed[i].last >= first)
                {
                    first = placed[i].first;
                }
            }
        }
        uint32_t end = frames_per_chunk * n;
        if (at_cut)
        {
            // This clip's text ends at the cut chunk's middle, or before it
            // where a held custom word begins.
            const uint32_t cut_split = (held < o0 + half) ? held - o0 : half;
            end = o0 + cut_split;
            if (held < frames)
            {
                g_engine->carry_held = static_cast<uint16_t>(held - o0);
            }
            g_engine->carry_kept = kNoToken;
            g_engine->carry_next = kNoToken;
            for (uint32_t f = o0; f < end; f++)
            {
                if (Emits(tok, f))
                {
                    g_engine->carry_kept = tok[f];
                }
            }
            for (uint32_t f = end; f < o0 + frames_per_chunk; f++)
            {
                if (Emits(tok, f))
                {
                    g_engine->carry_next = tok[f];
                    break;
                }
            }
            // The last frame of the cut chunk that a custom word this clip
            // wrote reaches to (such a word begins before the chunk).
            for (uint32_t i = 0; i < n_placed; i++)
            {
                if (placed[i].last >= o0 &&
                    (g_engine->carry_word_last == kNoFrame || placed[i].last - o0 > g_engine->carry_word_last))
                {
                    g_engine->carry_word_last = static_cast<uint16_t>(placed[i].last - o0);
                }
            }
        }
        g_text[0] = 'T';
        g_text[1] = ':';
        DecodeClip(tok, first, end, g_text + 2, sizeof(g_text) - 2);
        Publish(g_text);
        const uint32_t ms = g_api->ticks_ms() - t0;
        PublishF("S:clip of %u ms in %u ms; model reads %u KB in %u ms; heap peak %u KB",
                 static_cast<unsigned>(n * kChunkSize * 1000U / kSamplingRate), static_cast<unsigned>(ms),
                 static_cast<unsigned>(g_read_bytes / 1024), static_cast<unsigned>(g_read_ms),
                 static_cast<unsigned>(tlib::heap::MaxUsage() / 1024));
        stt_log("clip of %u chunks: %u ms (model reads %u KB in %u ms), heap peak %u KB of %u",
                static_cast<unsigned>(n), static_cast<unsigned>(ms), static_cast<unsigned>(g_read_bytes / 1024),
                static_cast<unsigned>(g_read_ms), static_cast<unsigned>(tlib::heap::MaxUsage() / 1024),
                static_cast<unsigned>(tlib::heap::Capacity() / 1024));
        return true;
    }

    // A clip at the cap: cut at the quietest chunk from kClipCutFrom on.
    bool TranscribeAtCap(void)
    {
        uint8_t cut = kClipMaxChunks - 1;
        for (uint8_t i = kClipCutFrom - 1; i < kClipMaxChunks; i++)
        {
            if (g_engine->energy[i] < g_engine->energy[cut])
            {
                cut = i;
            }
        }
        return Transcribe(static_cast<uint8_t>(cut + 1), true);
    }

    // The front end over every whole chunk in the FIFO; a clip at the cap is
    // transcribed once the chunk after it is ready. Returns when the FIFO
    // holds less than a chunk, or at a cancel or unload.
    void ProcessFifo(void)
    {
        for (;;)
        {
            Poll();
            if (Aborted() || g_fifo_count < kChunkSize)
            {
                return;
            }
            if (g_engine->count >= kClipMaxChunks)
            {
                TranscribeAtCap();
                continue;
            }
            FrontEndChunk();
        }
    }

    // The end of a listen or a file: the rest of the FIFO, the last partial
    // chunk, then the clip that is left.
    void Finish(void)
    {
        ProcessFifo();
        if (Aborted())
        {
            return;
        }
        if (g_fifo_count > 0)
        {
            if (g_engine->count >= kClipMaxChunks && !TranscribeAtCap())
            {
                return;
            }
            FrontEndChunk();
        }
        if (g_session_chunks >= kClipMinChunks && g_engine->count > 0)
        {
            Transcribe(g_engine->count, false);
        }
    }

    // A listen or a file is over: what was taken and lost, then D.
    void EndSession(void)
    {
        const uint32_t lost_ms = g_fifo_lost * 1000U / kSamplingRate;
        const bool was_listen = g_state == State::Listening;
        ClearAudio();
        ReleaseWork();
        g_capturing = false;
        g_stop_pending = false;
        g_cancel = false;
        g_state = State::Idle;
        if (was_listen)
        {
            PublishF("S:listen took %u ms of audio",
                     static_cast<unsigned>(g_taken_samples * 1000U / kSamplingRate));
        }
        if (lost_ms)
        {
            PublishF("E:%u ms of audio did not fit the buffer", static_cast<unsigned>(lost_ms));
        }
        if (was_listen && g_mic_dropped)
        {
            PublishF("E:the microphone dropped %u samples", static_cast<unsigned>(g_mic_dropped));
        }
        Publish("D");
    }

    // ── Commands taken while idle ────────────────────────────────────────────

    // The tensors the front end uses every chunk stay in memory for the session.
    const uint32_t kResidentIds[] = {
        conformer::TensorID::ENCODER_PRE_ENCODE_CONV0_WEIGHT_Q_INT8,
        conformer::TensorID::ENCODER_PRE_ENCODE_CONV0_BIAS_Q_INT32,
        conformer::TensorID::ENCODER_PRE_ENCODE_CONV1_WEIGHT_Q_INT8,
        conformer::TensorID::ENCODER_PRE_ENCODE_OUT_WEIGHT_Q_INT8,
        conformer::TensorID::MEL_FILTER_FLOAT32,
        conformer::TensorID::MEL_MEAN_FLOAT32,
        conformer::TensorID::MEL_STD_FLOAT32,
    };

    void CmdModel(const char *path)
    {
        // The custom words' table is in the resident blocks this load fills
        // again (CmdWords): the list is emptied first.
        words::Load("", 0, nullptr, nullptr, 0);
        if (g_model >= 0)
        {
            g_api->file_close(g_model);
            g_model = -1;
        }
        g_state = State::Loading;
        const uint32_t t0 = g_api->ticks_ms();
        g_model = g_api->file_open(path);
        g_model_pos = 0xFFFFFFFFu;
        if (g_model < 0)
        {
            g_state = State::NoModel;
            PublishF("E:cannot open the model file %.100s", path);
            return;
        }
        tlib::flash::FlashError err = tlib::flash::Initialize(g_resident, kResidentBytes);
        if (g_resident_b != nullptr)
        {
            tlib::flash::AddResidentRegion(g_resident_b, kResidentBBytes);
        }
#ifdef STT_MODEL_RESIDENT
        // Every tensor (config.h kResidentBytes).
        for (uint32_t id = 0; err == tlib::flash::FlashError::None && id < tlib::flash::TensorCount(); id++)
        {
            err = tlib::flash::MakeResident(id);
        }
#else
        for (uint32_t i = 0; err == tlib::flash::FlashError::None && i < sizeof(kResidentIds) / sizeof(kResidentIds[0]); i++)
        {
            err = tlib::flash::MakeResident(kResidentIds[i]);
        }
#endif
        if (err != tlib::flash::FlashError::None)
        {
            g_api->file_close(g_model);
            g_model = -1;
            g_state = State::NoModel;
            PublishF("E:model file %.100s: error %u", path, static_cast<unsigned>(err));
            return;
        }
        g_state = State::Idle;
        Publish("R");
        PublishF("S:model: %u tensors, %u KB resident, loaded in %u ms",
                 static_cast<unsigned>(tlib::flash::TensorCount()),
                 static_cast<unsigned>(tlib::flash::ResidentUsed() / 1024),
                 static_cast<unsigned>(g_api->ticks_ms() - t0));
    }

    void BeginSession(const State state)
    {
        ClearAudio();
        g_taken_samples = 0;
        g_session_chunks = 0;
        g_session_peak = 0;
        g_stop_pending = false;
        g_cancel = false;
        g_state = state;
    }

    // The session's ring holds its audio from its first frame on (a held
    // T-Deck microphone's session starts with the frames captured just
    // before it): all of it goes to the listen. A listen that gets no
    // working memory ends here (E:, then D).
    void CmdStart(void)
    {
        if (!g_api->mic_session_open())
        {
            Publish("E:no microphone session is open");
            return;
        }
        if (!TakeWork())
        {
            Publish("D");
            return;
        }
        BeginSession(State::Listening);
        g_mic_dropped0 = g_api->mic_dropped();
        g_mic_dropped = 0;
        g_capturing = true;
    }

    // A listen in progress: called by the worker loop until the session ends.
    void RunListen(void)
    {
        ProcessFifo();
        if (!g_cancel && g_stop_pending && !g_api->should_stop())
        {
            Finish();
        }
        if ((g_cancel || g_stop_pending) && !g_api->should_stop())
        {
            EndSession();
        }
    }

    uint32_t ReadU32(const uint8_t *p)
    {
        uint32_t v;
        memcpy(&v, p, sizeof(v));
        return v;
    }

#ifdef STT_PROFILE
    // The stage profile of a file (profile.h): each stage's share of the
    // file's `ms`, in ms. The sums go to 32 bits in units of 1024 cycles
    // (no 64-bit division or conversion: the host exports no libgcc).
    void PublishProfile(const uint32_t ms)
    {
        uint32_t k[stt_prof::kStages];
        float total = 0.0f;
        for (uint8_t s = 0; s < stt_prof::kStages; s++)
        {
            k[s] = static_cast<uint32_t>(stt_prof::Charged(static_cast<stt_prof::Stage>(s)) >> 10);
            total += static_cast<float>(k[s]);
        }
        char line[480];
        int at = snprintf(line, sizeof(line), "S:profile %u ms:", static_cast<unsigned>(ms));
        for (uint8_t s = 0; s < stt_prof::kStages && at < static_cast<int>(sizeof(line)); s++)
        {
            const float part = total > 0.0f ? static_cast<float>(k[s]) * static_cast<float>(ms) / total : 0.0f;
            at += snprintf(line + at, sizeof(line) - at, " %s %u%s", stt_prof::Name(static_cast<stt_prof::Stage>(s)),
                           static_cast<unsigned>(part + 0.5f), s + 1 < stt_prof::kStages ? "," : "");
        }
        Publish(line);
    }
#endif

    // Transcribe a WAV file: 16 kHz, mono, 16-bit PCM; the RIFF chunks are
    // walked to "fmt " and "data".
    void CmdFile(const char *path)
    {
        const int h = g_api->file_open(path);
        if (h < 0)
        {
            PublishF("E:cannot open %.100s", path);
            Publish("D");
            return;
        }
        uint8_t *tile = stt_tile();
        const uint32_t size = g_api->file_size(h);
        bool ok = size >= 12 && g_api->file_read(h, tile, 12) == 12 &&
                  memcmp(tile, "RIFF", 4) == 0 && memcmp(tile + 8, "WAVE", 4) == 0;
        uint32_t pos = 12, data_at = 0, data_len = 0;
        bool fmt_ok = false;
        while (ok && pos + 8 <= size && !data_at)
        {
            ok = g_api->file_seek(h, pos) && g_api->file_read(h, tile, 8) == 8;
            if (!ok)
            {
                break;
            }
            const uint32_t len = ReadU32(tile + 4);
            if (memcmp(tile, "fmt ", 4) == 0 && len >= 16)
            {
                ok = g_api->file_read(h, tile + 8, 16) == 16;
                const uint16_t format = static_cast<uint16_t>(tile[8] | (tile[9] << 8));
                const uint16_t channels = static_cast<uint16_t>(tile[10] | (tile[11] << 8));
                const uint32_t rate = ReadU32(tile + 12);
                const uint16_t bits = static_cast<uint16_t>(tile[22] | (tile[23] << 8));
                fmt_ok = format == 1 && channels == 1 && rate == kSamplingRate && bits == 16;
            }
            else if (memcmp(tile, "data", 4) == 0)
            {
                data_at = pos + 8;
                data_len = len;
            }
            pos += 8 + len + (len & 1);
        }
        if (!ok || !fmt_ok || !data_at)
        {
            g_api->file_close(h);
            PublishF("E:%.100s is not a 16 kHz mono 16-bit WAV file", path);
            Publish("D");
            return;
        }
        if (data_at + data_len > size)
        {
            data_len = size - data_at;   // a recording cut off before its header update
        }

        if (!TakeWork())
        {
            g_api->file_close(h);
            Publish("D");
            return;
        }
        BeginSession(State::File);
        const uint32_t t0 = g_api->ticks_ms();
#ifdef STT_PROFILE
        stt_prof::Reset();
#endif
        uint32_t left = data_len & ~1u;
        ok = g_api->file_seek(h, data_at);
        while (ok && left && !Aborted())
        {
            // Fill the FIFO through the tile, then run the front end on it.
            uint32_t n = left < kTileBytes ? left : kTileBytes;
            const uint32_t space_bytes = (kAudioFifoSamples - g_fifo_count) * 2;
            if (n > space_bytes)
            {
                n = space_bytes;
            }
            if (n)
            {
                ok = g_api->file_read(h, tile, n) == static_cast<int32_t>(n);
                const uint32_t samples = n / 2;
                const int16_t *src = reinterpret_cast<const int16_t *>(tile);
                for (uint32_t i = 0; ok && i < samples; i++)
                {
                    g_fifo[(g_fifo_head + g_fifo_count) % kAudioFifoSamples] = src[i];
                    g_fifo_count++;
                }
                g_taken_samples += samples;
                left -= n;
            }
            ProcessFifo();
        }
        g_api->file_close(h);
        if (!ok)
        {
            PublishF("E:read error in %.100s", path);
        }
        else if (!Aborted())
        {
            Finish();
            stt_log("file %s: %u ms of audio in %u ms", path,
                    static_cast<unsigned>(g_taken_samples * 1000U / kSamplingRate),
                    static_cast<unsigned>(g_api->ticks_ms() - t0));
#ifdef STT_PROFILE
            PublishProfile(g_api->ticks_ms() - t0);
#endif
        }
        if (!g_api->should_stop())
        {
            EndSession();
        }
    }

    // The custom words (words.h) become those of a word file, read whole
    // through the tile; their table is the largest part of the resident
    // blocks the model left free (a model command fills them again). With no
    // model loaded, or a file that cannot be opened or read or is larger
    // than the tile, the list is empty.
    void CmdWords(const char *path)
    {
        if (g_state != State::Idle)
        {
            words::Load("", 0, nullptr, nullptr, 0);
            Publish("S:words 0: no model loaded");
            return;
        }
        const int h = g_api->file_open(path);
        if (h < 0)
        {
            words::Load("", 0, nullptr, nullptr, 0);
            PublishF("S:words 0: cannot open %.100s", path);
            return;
        }
        const uint32_t size = g_api->file_size(h);
        uint8_t *tile = stt_tile();
        const bool fits = size <= kTileBytes;
        const bool ok = fits && (size == 0 || g_api->file_read(h, tile, size) == static_cast<int32_t>(size));
        g_api->file_close(h);
        if (!ok)
        {
            words::Load("", 0, nullptr, nullptr, 0);
            PublishF("S:words 0: %.100s %s", path, fits ? "could not be read" : "is too large");
            return;
        }
        size_t table_bytes = 0;
        uint8_t *table = tlib::flash::ResidentFree(&table_bytes);
        if (table_bytes > words::kTableMaxBytes)
        {
            table_bytes = words::kTableMaxBytes;
        }
        uint32_t skipped = 0;
        const uint32_t n = words::Load(reinterpret_cast<const char *>(tile), size, &skipped,
                                       reinterpret_cast<uint16_t *>(table), table_bytes);
        char left[32] = "";
        if (skipped)
        {
            snprintf(left, sizeof(left), " (%u left out)", static_cast<unsigned>(skipped));
        }
        PublishF("S:words %u%s, table %u of %u bytes", static_cast<unsigned>(n), left,
                 static_cast<unsigned>(words::TableBytes()), static_cast<unsigned>(table_bytes));
    }

    void HandleCommand(char *cmd)
    {
        const bool ready = g_state == State::Idle;
        if (strncmp(cmd, "model ", 6) == 0)
        {
            CmdModel(cmd + 6);
        }
        else if (strncmp(cmd, "words ", 6) == 0)
        {
            CmdWords(cmd + 6);
        }
        else if (strcmp(cmd, "start") == 0)
        {
            if (ready)
            {
                CmdStart();
            }
            else
            {
                Publish("E:no model loaded");
            }
        }
        else if (strcmp(cmd, "stop") == 0)
        {
            CmdStop();
        }
        else if (strcmp(cmd, "cancel") == 0)
        {
            CmdCancel();
        }
        else if (strncmp(cmd, "file ", 5) == 0)
        {
            if (ready)
            {
                CmdFile(cmd + 5);
            }
            else
            {
                Publish("E:no model loaded");
                Publish("D");
            }
        }
        else
        {
            PublishF("E:unknown command: %.60s", cmd);
        }
    }

    // ── Plugin entry points ──────────────────────────────────────────────────

    bool stt_init(const AudioPlugHostApi *api, void *const *blocks)
    {
        g_api = api;
        g_internal = static_cast<uint8_t *>(blocks[0]);
        g_resident = static_cast<uint8_t *>(blocks[1]);
        g_resident_b = static_cast<uint8_t *>(blocks[2]);
        g_state = State::NoModel;
        return true;
    }

    void stt_worker(const AudioPlugHostApi *api)
    {
        while (!api->should_stop())
        {
            if (g_state == State::Listening)
            {
                RunListen();
                if (g_state == State::Listening)
                {
                    api->wait(50);
                }
                continue;
            }
            api->wait(200);
            uint32_t n;
            while (g_state != State::Listening && !api->should_stop() &&
                   (n = api->command(g_cmd, AUDIOPLUG_CMD_MAX)) != 0)
            {
                g_cmd[n] = 0;
                HandleCommand(g_cmd);
            }
        }
        g_capturing = false;
        ReleaseWork();
    }

    void stt_status(char *out, uint32_t n)
    {
        if (g_transcribing)
        {
            const uint32_t tenths = g_clip_chunks * 36 / 10;   // 360 ms chunks
            snprintf(out, n, "transcribing %u.%u s", static_cast<unsigned>(tenths / 10),
                     static_cast<unsigned>(tenths % 10));
            return;
        }
        switch (g_state)
        {
        case State::NoModel:
            snprintf(out, n, "no model");
            break;
        case State::Loading:
            snprintf(out, n, "loading the model");
            break;
        case State::Idle:
            snprintf(out, n, "ready");
            break;
        case State::Listening:
            snprintf(out, n, "listening %u.%u s", static_cast<unsigned>(g_taken_samples / kSamplingRate),
                     static_cast<unsigned>((g_taken_samples % kSamplingRate) / (kSamplingRate / 10)));
            break;
        case State::File:
            snprintf(out, n, "reading the file, %u s", static_cast<unsigned>(g_taken_samples / kSamplingRate));
            break;
        }
    }

    void stt_deinit(const AudioPlugHostApi *api)
    {
        if (g_model >= 0)
        {
            api->file_close(g_model);
            g_model = -1;
        }
        g_api = nullptr;
    }
} // namespace

// ── Engine hooks (port.h) ────────────────────────────────────────────────────

extern "C" void stt_log(const char *fmt, ...)
{
    if (!g_api)
    {
        return;
    }
    char line[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    g_api->log("%s", line);
}

// A failed assert (newlib's <assert.h> calls this): logged, then the trap
// stops the device with the plugin's backtrace.
extern "C" void __assert_func(const char *file, int line, const char *func, const char *expr)
{
    stt_log("FAIL: assert %s at %s:%d (%s)", expr, file, line, func ? func : "?");
    __builtin_trap();
}

bool stt_model_read(uint32_t offset, void *dst, uint32_t len)
{
    STT_PROF(kRead);
    if (g_model < 0)
    {
        stt_log("FAIL: model read with no model open");
        return false;
    }
    const uint32_t t0 = g_api->ticks_ms();
    if (offset != g_model_pos)
    {
        if (!g_api->file_seek(g_model, offset))
        {
            g_model_pos = 0xFFFFFFFFu;
            stt_log("FAIL: model seek to %u", static_cast<unsigned>(offset));
            return false;
        }
        g_model_pos = offset;
    }
    uint8_t *out = static_cast<uint8_t *>(dst);
    const bool direct = IsTile(dst);
    uint32_t done = 0;
    while (done < len)
    {
        uint32_t n = len - done;
        uint8_t *target = out + done;
        if (!direct)
        {
            if (n > kTileBytes)
            {
                n = kTileBytes;
            }
            target = stt_tile();
        }
        const int32_t got = g_api->file_read(g_model, target, n);
        if (got != static_cast<int32_t>(n))
        {
            g_model_pos = 0xFFFFFFFFu;
            stt_log("FAIL: model read of %u bytes at %u returned %d", static_cast<unsigned>(n),
                    static_cast<unsigned>(offset + done), static_cast<int>(got));
            return false;
        }
        if (!direct)
        {
            memcpy(out + done, target, n);
        }
        done += n;
    }
    g_model_pos = offset + len;
    g_read_bytes += len;
    g_read_ms += g_api->ticks_ms() - t0;
    return true;
}

uint8_t *stt_tile(void) { return g_internal; }

int32_t *stt_bias_tile(void) { return reinterpret_cast<int32_t *>(g_internal + kTileBytes); }

void stt_tile_done(void) { Poll(); }

bool stt_layer_done(uint16_t layer)
{
    (void)layer;
    Poll();
    return Aborted();
}

// The module's one export (build.ps1 hides every other symbol).
extern "C" __attribute__((visibility("default"))) const AudioPlugDesc audioplug_ops = {
    AUDIO_PLUGIN_ABI_VERSION,
    "stt",
    { { { kInternalBytes,                                       AUDIOPLUG_MEM_INTERNAL },
        { kResidentBytes,                                       AUDIOPLUG_MEM_PSRAM },
        { kResidentBBytes,                                      kResidentBBytes ? AUDIOPLUG_MEM_PSRAM : AUDIOPLUG_MEM_NONE },
        { 0,                                                    AUDIOPLUG_MEM_NONE } },
      8 * 1024 },
    stt_init,
    stt_worker,
    stt_status,
    stt_deinit,
};
