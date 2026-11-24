// words.h — custom words (plugin.cpp `words <path>`): words the user typed,
// looked for in each clip's scores and written in place of what the model's
// top tokens spell there.
//
// The method is the CTC word spotter of "Fast Context-Biasing for CTC and
// Transducer ASR models with CTC-based Word Spotter" (Andrusenko et al.,
// Interspeech 2024; NVIDIA NeMo's context_biasing, Apache-2.0), reduced to
// one comparison over the same frames:
//   rel[f][k] = score[f][k] - score[f][top token of f]            (<= 0)
// A word's spelling (vocabulary pieces p1..pL) is aligned over a span of
// frames the CTC way (blanks between pieces, a piece may repeat), every
// frame of the span covered; G = the sum of rel over the span. A span starts
// right after a word of the model's own result ends (or at frame 0) and
// ends right before one starts (or at the last frame), so it replaces whole
// words of that result or sits in a gap. The word is taken when
//   G + kPieceBonus * L - kTokenCost * n >= 0
// (n = the tokens of the model's result in the span; the two constants are
// the paper's context-biasing weight and CTC alignment weight). What a taken
// word claims of the clip is its core: from the first to the last frame that
// holds one of its pieces or a token of the model's result in its span (the
// blank frames at a span's two ends are left to the words on both sides);
// where two cores overlap, the larger left side wins.

#ifndef WORDS_H_
#define WORDS_H_

#include <cstddef>
#include <cstdint>

namespace words
{
    // A custom word in a clip's token sequence: kFirstToken + its index in
    // the list (the vocabulary's tokens are 0..1023, the blank is 1024).
    inline constexpr uint32_t kFirstToken{1025};
    inline constexpr uint32_t kMaxWords{64};
    // The most frames of a clip Spot takes (a clip is at most 11 chunks of 8).
    inline constexpr uint32_t kMaxFrames{96};
    // The most of a table Load uses (a way is named by a 16-bit offset).
    inline constexpr size_t kTableMaxBytes{2 * 0xFFFF};

    // In the scores' units (natural log): the bonus a spelling gets per
    // piece, and what each token of the model's result in its span costs it.
    inline constexpr float kPieceBonus{3.0f};
    inline constexpr float kTokenCost{0.5f};

    /**
     * Replaces the list with the words of a word file's text. A line is
     * "<text to write>" or "<text to write> = <spelling>, <spelling>, ..."
     * (what to listen for; without it, the text itself in lower case with
     * '-' as a space). Empty lines and lines that begin with '#' are
     * skipped. A spelling is written with the vocabulary's pieces in every
     * way that takes at most one piece more than the shortest (the fewest
     * pieces first, up to 128 ways a word). The ways go into `table`, 2
     * bytes each and 2 more a piece, and Spot reads them there until the
     * next Load; a word none of whose spellings can be written, or that
     * finds no room in the table, is left out.
     *
     * @param   text    The file's bytes (need not end with a NUL)
     * @param   len     Their count
     * @param   skipped Receives the number of lines left out (may be nullptr)
     * @param   table   Memory for the ways, 2-byte aligned (nullptr when
     *                  table_bytes is 0)
     * @param   table_bytes Its size (at most kTableMaxBytes of it is used)
     *
     * @returns The number of words in the list
     */
    uint32_t Load(const char *text, size_t len, uint32_t *skipped, uint16_t *table, size_t table_bytes);

    // The number of words in the list.
    uint32_t Count(void);

    // Bytes of the table the list's ways take.
    size_t TableBytes(void);

    // The text to write for a token >= kFirstToken of the list, else nullptr.
    const char *Text(uint32_t token);

    // A word Spot put into a clip: its index, and the first and last frame
    // of its core.
    struct Placed
    {
        uint16_t word;
        uint16_t first;
        uint16_t last;
    };

    /**
     * Looks for the list's words in a clip and writes the ones it takes into
     * the clip's tokens: the frames of a taken span become blank, except the
     * first frame of the word's core, which gets kFirstToken + the word's
     * index. A taken word whose core begins at hold_from or later is held
     * instead: tok keeps the model's tokens there, for a caller that leaves
     * the word to its next clip (plugin.cpp, a clip that ends at a cut).
     *
     * @param   scores  [frames x width] the model's scores, row-major
     * @param   frames  Frames of the clip (more than kMaxFrames: nothing is done)
     * @param   width   Scores per frame (the vocabulary and the blank)
     * @param   tok     [frames] the top token of each frame; rewritten
     * @param   from    Spans start at this frame or later (a frame past 0
     *                  counts as the frame after a word)
     * @param   hold_from  Words whose core begins at this frame or later are
     *                  held (frames or more: none is)
     * @param   placed  Receives the words written, in no order
     * @param   cap     Room in placed
     * @param   held    Receives the first frame of the earliest held core,
     *                  or frames when no word is held
     *
     * @returns The number of words written
     */
    uint32_t Spot(const float *scores, uint32_t frames, uint32_t width, uint32_t *tok, uint32_t from,
                  uint32_t hold_from, Placed *placed, uint32_t cap, uint32_t *held);
} // words

#endif
