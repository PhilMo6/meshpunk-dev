// words.cpp — custom words: the list (Load) and the spotter (Spot). The
// method is described in words.h.

#include "words.h"

#include <cstring>

#include <conformer_tokenizer.h>

namespace words
{
    namespace
    {
        constexpr uint32_t kTextMax{32};         // a word's text, NUL included
        constexpr uint32_t kListenMax{48};       // a spelling to listen for, its leading space and NUL included
        constexpr uint32_t kMaxPieces{12};       // pieces of one way to write a spelling
        constexpr uint32_t kExtraPieces{1};      // ways of up to this many pieces over the shortest are kept
        constexpr uint32_t kMaxWays{2048};       // ways to write, all words together
        constexpr uint32_t kMaxWaysPerWord{128};
        constexpr uint32_t kMaxPieceLen{16};     // more than the longest vocabulary piece (14 bytes)
        constexpr uint32_t kMaxStates{2 * kMaxPieces + 1};
        constexpr uint32_t kMaxCandidates{48};
        constexpr uint32_t kVocabulary{conformer::kBlankToken};
        constexpr uint16_t kNoPiece{0xFFFF};
        constexpr uint8_t kNoWay{0xFF};
        constexpr float kNone{-1.0e30f};

        // One way to write a word's spelling with vocabulary pieces.
        struct Way
        {
            uint16_t piece[kMaxPieces];
            uint8_t n;
            uint8_t word;
        };

        char g_text[kMaxWords][kTextMax];
        uint32_t g_words{0};
        Way g_way[kMaxWays];
        uint32_t g_ways{0};

        uint8_t g_piece_len[kVocabulary];
        bool g_piece_len_set{false};

        // Load's working state for the spelling being written.
        char g_listen[kListenMax];
        uint32_t g_listen_len{0};
        uint16_t g_match[kListenMax][kMaxPieceLen];   // [position][length] = the piece that is there
        uint8_t g_need[kListenMax + 1];               // fewest pieces from a position to the end
        uint16_t g_cur[kMaxPieces];
        uint32_t g_word_ways{0};                      // ways the word being loaded has so far

        // A way's alignment over a span that Spot may take. Its core is what
        // it claims of the clip: from the first to the last frame that holds
        // one of its pieces or a token of the result in its span. The blank
        // frames at a span's two ends are outside the core: the spans of two
        // words next to each other share the blank frames between them.
        struct Candidate
        {
            float margin;
            uint16_t way;
            uint16_t first;        // the span's first frame
            uint16_t last;         // its last frame
            uint16_t core_first;   // set when Spot looks at it for taking
            uint16_t core_last;
            bool held;             // taken, and left to the caller's next clip (Spot's hold_from)
        };

        // Spot's working state.
        uint8_t g_start[kMaxFrames];   // a span may start at this frame
        uint8_t g_end[kMaxFrames];     // a span may end at this frame
        uint8_t g_tokens_before[kMaxFrames + 1];   // tokens of the result that begin before this frame
        float g_base[kMaxFrames];      // the frame's top score
        uint8_t g_back[kMaxFrames][kMaxStates];
        Candidate g_cand[kMaxCandidates];
        uint32_t g_cands{0};

        char Lower(const char c)
        {
            return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
        }

        bool IsSpace(const char c)
        {
            return c == ' ' || c == '\t' || c == '\r';
        }

        // Every way to write g_listen from `pos` on with exactly `target`
        // pieces, `used` of them placed in g_cur.
        void Walk(const uint32_t pos, const uint32_t used, const uint32_t target, const uint8_t word)
        {
            if (pos == g_listen_len)
            {
                if (used != target || g_ways >= kMaxWays || g_word_ways >= kMaxWaysPerWord)
                {
                    return;
                }
                for (uint32_t i = g_ways - g_word_ways; i < g_ways; i++)
                {
                    if (g_way[i].n == used && memcmp(g_way[i].piece, g_cur, used * sizeof(uint16_t)) == 0)
                    {
                        return;   // another spelling of this word is written the same way
                    }
                }
                Way &w = g_way[g_ways];
                memcpy(w.piece, g_cur, used * sizeof(uint16_t));
                w.n = static_cast<uint8_t>(used);
                w.word = word;
                g_ways++;
                g_word_ways++;
                return;
            }
            for (uint32_t len = 1; len < kMaxPieceLen && pos + len <= g_listen_len; len++)
            {
                const uint16_t id = g_match[pos][len];
                if (id == kNoPiece || g_need[pos + len] == kNoWay || used + 1 + g_need[pos + len] > target)
                {
                    continue;
                }
                g_cur[used] = id;
                Walk(pos + len, used + 1, target, word);
            }
        }

        // The ways to write g_listen (g_listen_len bytes), added to `word`.
        void AddSpelling(const uint8_t word)
        {
            if (!g_piece_len_set)
            {
                for (uint32_t t = 0; t < kVocabulary; t++)
                {
                    g_piece_len[t] = static_cast<uint8_t>(strlen(conformer::Piece(t)));
                }
                g_piece_len_set = true;
            }
            for (uint32_t pos = 0; pos < g_listen_len; pos++)
            {
                for (uint32_t len = 0; len < kMaxPieceLen; len++)
                {
                    g_match[pos][len] = kNoPiece;
                }
            }
            for (uint32_t t = 1; t < kVocabulary; t++)   // token 0 is the model's "unknown" piece
            {
                const uint32_t len = g_piece_len[t];
                if (len == 0 || len >= kMaxPieceLen || len > g_listen_len)
                {
                    continue;
                }
                const char *piece = conformer::Piece(t);
                for (uint32_t pos = 0; pos + len <= g_listen_len; pos++)
                {
                    if (memcmp(g_listen + pos, piece, len) == 0)
                    {
                        g_match[pos][len] = static_cast<uint16_t>(t);
                    }
                }
            }
            g_need[g_listen_len] = 0;
            for (uint32_t pos = g_listen_len; pos-- > 0;)
            {
                uint8_t best = kNoWay;
                for (uint32_t len = 1; len < kMaxPieceLen && pos + len <= g_listen_len; len++)
                {
                    if (g_match[pos][len] != kNoPiece && g_need[pos + len] != kNoWay && g_need[pos + len] + 1 < best)
                    {
                        best = static_cast<uint8_t>(g_need[pos + len] + 1);
                    }
                }
                g_need[pos] = best;
            }
            if (g_need[0] == kNoWay)
            {
                return;
            }
            for (uint32_t target = g_need[0]; target <= g_need[0] + kExtraPieces && target <= kMaxPieces; target++)
            {
                Walk(0, 0, target, word);
            }
        }

        // g_listen = a space and the bytes [s, e) in lower case, '-' as a
        // space; false when they do not fit.
        bool SetListen(const char *s, const char *e)
        {
            if (static_cast<size_t>(e - s) + 2 > kListenMax)
            {
                return false;
            }
            g_listen[0] = ' ';
            g_listen_len = 1;
            for (const char *p = s; p < e; p++)
            {
                const char c = Lower(*p);
                g_listen[g_listen_len++] = (c == '-') ? ' ' : c;
            }
            g_listen[g_listen_len] = 0;
            return true;
        }

        // One line of the word file: [s, e) with no line break.
        bool AddLine(const char *s, const char *e)
        {
            const char *eq = s;
            while (eq < e && *eq != '=')
            {
                eq++;
            }
            const char *te = eq;
            while (te > s && IsSpace(te[-1]))
            {
                te--;
            }
            const size_t tn = static_cast<size_t>(te - s);
            if (tn == 0 || tn >= kTextMax || g_words >= kMaxWords)
            {
                return false;
            }
            const uint8_t word = static_cast<uint8_t>(g_words);
            g_word_ways = 0;
            if (eq == e)
            {
                if (SetListen(s, te))
                {
                    AddSpelling(word);
                }
            }
            else
            {
                const char *p = eq + 1;
                while (p < e)
                {
                    const char *q = p;
                    while (q < e && *q != ',')
                    {
                        q++;
                    }
                    const char *a = p;
                    const char *b = q;
                    while (a < b && IsSpace(*a))
                    {
                        a++;
                    }
                    while (b > a && IsSpace(b[-1]))
                    {
                        b--;
                    }
                    if (b > a && SetListen(a, b))
                    {
                        AddSpelling(word);
                    }
                    p = q + 1;
                }
            }
            if (g_word_ways == 0)
            {
                return false;
            }
            memcpy(g_text[word], s, tn);
            g_text[word][tn] = 0;
            g_words++;
            return true;
        }

        // The score a state adds at a frame: its piece's (odd states) or
        // the blank's (even states), relative to the frame's top score.
        inline float Rel(const float *row, const float base, const Way &w, const uint32_t state)
        {
            return row[(state & 1u) ? w.piece[state >> 1] : kVocabulary] - base;
        }

        // May state s be entered from state s - 2 (the blank between two
        // pieces left out)? Only between two different pieces.
        inline bool Skips(const Way &w, const uint32_t s)
        {
            return (s & 1u) && s >= 3 && w.piece[s >> 1] != w.piece[(s >> 1) - 1];
        }

        void Offer(const float margin, const uint32_t way, const uint32_t first, const uint32_t last)
        {
            uint32_t at = g_cands;
            if (g_cands == kMaxCandidates)
            {
                at = 0;
                for (uint32_t i = 1; i < g_cands; i++)
                {
                    if (g_cand[i].margin < g_cand[at].margin)
                    {
                        at = i;
                    }
                }
                if (g_cand[at].margin >= margin)
                {
                    return;
                }
            }
            else
            {
                g_cands++;
            }
            g_cand[at] = Candidate{margin, static_cast<uint16_t>(way), static_cast<uint16_t>(first),
                                   static_cast<uint16_t>(last), 0, 0, false};
        }

        // One way over the whole clip: for each frame a span may end at, the
        // best alignment that ends there, offered when it is taken.
        void SpotWay(const float *z, const uint32_t frames, const uint32_t width, const uint32_t way)
        {
            const Way &w = g_way[way];
            const uint32_t states = 2u * w.n + 1u;
            const float bonus = kPieceBonus * static_cast<float>(w.n);
            float v[kMaxStates], nv[kMaxStates];
            uint16_t from[kMaxStates], nfrom[kMaxStates];
            for (uint32_t s = 0; s < states; s++)
            {
                v[s] = kNone;
                from[s] = 0;
            }
            for (uint32_t f = 0; f < frames; f++)
            {
                const float *row = z + static_cast<size_t>(f) * width;
                const float base = g_base[f];
                for (uint32_t s = 0; s < states; s++)
                {
                    float best = v[s];
                    uint16_t start = from[s];
                    if (s >= 1 && v[s - 1] > best)
                    {
                        best = v[s - 1];
                        start = from[s - 1];
                    }
                    if (Skips(w, s) && v[s - 2] > best)
                    {
                        best = v[s - 2];
                        start = from[s - 2];
                    }
                    if (g_start[f] && s <= 1 && best < 0.0f)
                    {
                        best = 0.0f;
                        start = static_cast<uint16_t>(f);
                    }
                    if (best > kNone * 0.5f)
                    {
                        nv[s] = best + Rel(row, base, w, s);
                        nfrom[s] = start;
                    }
                    else
                    {
                        nv[s] = kNone;
                        nfrom[s] = 0;
                    }
                }
                memcpy(v, nv, states * sizeof(float));
                memcpy(from, nfrom, states * sizeof(uint16_t));
                if (g_end[f])
                {
                    const uint32_t s = (v[states - 1] >= v[states - 2]) ? states - 1 : states - 2;
                    if (v[s] > kNone * 0.5f)
                    {
                        const float margin = v[s] + bonus -
                            kTokenCost * static_cast<float>(g_tokens_before[f + 1] - g_tokens_before[from[s]]);
                        if (margin >= 0.0f)
                        {
                            Offer(margin, way, from[s], f);
                        }
                    }
                }
            }
        }

        // The best alignment of a way over the frames [first, last]: the
        // first and the last frame a piece lies on.
        void PieceFrames(const float *z, const uint32_t width, const Way &w, const uint32_t first, const uint32_t last,
                         uint16_t *piece_first, uint16_t *piece_last)
        {
            const uint32_t states = 2u * w.n + 1u;
            float v[kMaxStates], nv[kMaxStates];
            for (uint32_t f = first; f <= last; f++)
            {
                const float *row = z + static_cast<size_t>(f) * width;
                const float base = g_base[f];
                uint8_t *back = g_back[f - first];
                for (uint32_t s = 0; s < states; s++)
                {
                    float best;
                    uint8_t src;
                    if (f == first)
                    {
                        best = (s <= 1) ? 0.0f : kNone;
                        src = static_cast<uint8_t>(s);
                    }
                    else
                    {
                        best = v[s];
                        src = static_cast<uint8_t>(s);
                        if (s >= 1 && v[s - 1] > best)
                        {
                            best = v[s - 1];
                            src = static_cast<uint8_t>(s - 1);
                        }
                        if (Skips(w, s) && v[s - 2] > best)
                        {
                            best = v[s - 2];
                            src = static_cast<uint8_t>(s - 2);
                        }
                    }
                    nv[s] = (best > kNone * 0.5f) ? best + Rel(row, base, w, s) : kNone;
                    back[s] = src;
                }
                memcpy(v, nv, states * sizeof(float));
            }
            uint32_t s = (v[states - 1] >= v[states - 2]) ? states - 1 : states - 2;
            *piece_first = static_cast<uint16_t>(last);
            *piece_last = static_cast<uint16_t>(first);
            for (uint32_t f = last + 1; f-- > first;)
            {
                if (s & 1u)
                {
                    if (f > *piece_last)
                    {
                        *piece_last = static_cast<uint16_t>(f);
                    }
                    *piece_first = static_cast<uint16_t>(f);
                }
                s = g_back[f - first][s];
            }
        }
    } // namespace

    uint32_t Load(const char *text, const size_t len, uint32_t *skipped)
    {
        g_words = 0;
        g_ways = 0;
        uint32_t left_out = 0;
        const char *end = text + len;
        const char *s = text;
        while (s < end)
        {
            const char *e = s;
            while (e < end && *e != '\n')
            {
                e++;
            }
            const char *a = s;
            const char *b = e;
            while (a < b && IsSpace(*a))
            {
                a++;
            }
            while (b > a && IsSpace(b[-1]))
            {
                b--;
            }
            if (b > a && *a != '#' && !AddLine(a, b))
            {
                left_out++;
            }
            s = e + 1;
        }
        if (skipped != nullptr)
        {
            *skipped = left_out;
        }
        return g_words;
    }

    uint32_t Count(void)
    {
        return g_words;
    }

    const char *Text(const uint32_t token)
    {
        return (token >= kFirstToken && token - kFirstToken < g_words) ? g_text[token - kFirstToken] : nullptr;
    }

    uint32_t Spot(const float *z, const uint32_t frames, const uint32_t width, uint32_t *tok, const uint32_t from,
                  const uint32_t hold_from, Placed *placed, const uint32_t cap, uint32_t *held)
    {
        *held = frames;
        if (g_ways == 0 || frames == 0 || frames > kMaxFrames || width <= kVocabulary)
        {
            return 0;
        }

        // Where a span may start and end: around the words of the result in
        // tok (a word begins at the first token and at each piece that
        // begins with a space; a custom word already in tok is a word).
        memset(g_start, 0, frames);
        memset(g_end, 0, frames);
        g_start[0] = 1;
        g_end[frames - 1] = 1;
        bool in_word = false;
        uint32_t word_last = 0;
        uint8_t n_tokens = 0;
        for (uint32_t f = 0; f < frames; f++)
        {
            g_tokens_before[f] = n_tokens;
            const uint32_t t = tok[f];
            if (t == kVocabulary || (f > 0 && tok[f - 1] == t))
            {
                continue;
            }
            n_tokens++;
            uint32_t run_last = f;
            while (run_last + 1 < frames && tok[run_last + 1] == t)
            {
                run_last++;
            }
            if (!in_word || t > kVocabulary || conformer::Piece(t)[0] == ' ')
            {
                if (in_word && word_last + 1 < frames)
                {
                    g_start[word_last + 1] = 1;
                }
                if (f >= 1)
                {
                    g_end[f - 1] = 1;
                }
                in_word = true;
            }
            word_last = run_last;
        }
        g_tokens_before[frames] = n_tokens;
        if (in_word && word_last + 1 < frames)
        {
            g_start[word_last + 1] = 1;
        }
        if (from > 0 && from < frames)
        {
            memset(g_start, 0, from);
            g_start[from] = 1;
        }
        else if (from >= frames)
        {
            return 0;
        }

        for (uint32_t f = 0; f < frames; f++)
        {
            const float *row = z + static_cast<size_t>(f) * width;
            float top = row[0];
            for (uint32_t k = 1; k <= kVocabulary; k++)
            {
                if (row[k] > top)
                {
                    top = row[k];
                }
            }
            g_base[f] = top;
        }

        g_cands = 0;
        for (uint32_t way = 0; way < g_ways; way++)
        {
            SpotWay(z, frames, width, way);
        }

        // The candidates Spot takes, the largest margin first; one whose
        // core overlaps the core of a candidate taken before it is dropped.
        // A taken one whose core begins at hold_from or later is held: it
        // keeps its frames from the candidates after it, and is not written.
        for (uint32_t i = 1; i < g_cands; i++)
        {
            const Candidate c = g_cand[i];
            uint32_t j = i;
            while (j > 0 && g_cand[j - 1].margin < c.margin)
            {
                g_cand[j] = g_cand[j - 1];
                j--;
            }
            g_cand[j] = c;
        }
        uint32_t taken = 0;
        for (uint32_t i = 0; i < g_cands; i++)
        {
            Candidate &c = g_cand[i];
            bool free = taken < cap;
            if (free)
            {
                PieceFrames(z, width, g_way[c.way], c.first, c.last, &c.core_first, &c.core_last);
                for (uint32_t f = c.first; f <= c.last; f++)
                {
                    if (tok[f] != kVocabulary)
                    {
                        if (f < c.core_first)
                        {
                            c.core_first = static_cast<uint16_t>(f);
                        }
                        if (f > c.core_last)
                        {
                            c.core_last = static_cast<uint16_t>(f);
                        }
                    }
                }
                for (uint32_t k = 0; k < i && free; k++)
                {
                    const Candidate &o = g_cand[k];
                    if (o.margin != kNone && !(c.core_last < o.core_first || c.core_first > o.core_last))
                    {
                        free = false;
                    }
                }
            }
            if (!free)
            {
                c.margin = kNone;   // dropped: it shadows nothing after it
                continue;
            }
            c.held = c.core_first >= hold_from;
            if (!c.held)
            {
                taken++;
            }
            else if (c.core_first < *held)
            {
                *held = c.core_first;
            }
        }
        // The spans of the words to write become blank, then each word's
        // token goes on the first frame of its core (a frame two spans share
        // is blank).
        for (uint32_t i = 0; i < g_cands; i++)
        {
            const Candidate &c = g_cand[i];
            if (c.margin != kNone && !c.held)
            {
                for (uint32_t f = c.first; f <= c.last; f++)
                {
                    tok[f] = kVocabulary;
                }
            }
        }
        uint32_t n = 0;
        for (uint32_t i = 0; i < g_cands; i++)
        {
            const Candidate &c = g_cand[i];
            if (c.margin != kNone && !c.held)
            {
                const uint8_t word = g_way[c.way].word;
                tok[c.core_first] = kFirstToken + word;
                placed[n++] = Placed{word, c.core_first, c.core_last};
            }
        }
        return n;
    }
} // words
