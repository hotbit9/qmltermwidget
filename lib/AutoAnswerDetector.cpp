/*
    Copyright (c) 2026 Alex Fabri
    https://crtplus.fromhelloworld.com
    https://github.com/hotbit9

    This file is part of CRT Plus.

    CRT Plus is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    CRT Plus is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with CRT Plus.  If not, see <http://www.gnu.org/licenses/>.
*/

#include "AutoAnswerDetector.h"

#include "prompt_block.h"   // the daemon's question recogniser, compiled into this library too
#include "local_protocol.h" // TAB_AI_*
#include "ai_names.h"       // is_remote_login_program

#include <string>
#include <QRegularExpression>

namespace Konsole
{

// ---------------------------------------------------------------------------
// Special glyphs (same as the daemon recognizer). BMP => one QChar. (The
// U+2500 box-top rule is no longer a gating glyph — see matchVariantAtRow (1).)
// ---------------------------------------------------------------------------
static constexpr char16_t GLYPH_POINTER = 0x276F;  // ❯ selection pointer

// Command-context rows ABOVE the question folded into the per-box latch key
// (regionHash). Bash renders the IDENTICAL generic two-option box ("Do you want
// to proceed?" / "1. Yes" / "2. No") for EVERY command, so a key over only the
// question + options collides across distinct prompts; K rows reach the command
// preview + any warning line to make each box's hash distinct. The key never
// extends BELOW the options (that status/spinner area repaints and would break
// same-box dedup). Full rationale at the regionHash computation in matchVariantAtRow.
static constexpr int kRegionContextRows = 8;

// ---------------------------------------------------------------------------
// Agent prompt-variant registry. Ported from the session daemon's own registry
// and widened to every captured family
// (docs/auto-answer-fixtures/CAPTURES2.txt/CAPTURES3):
//   * Bash "Do you want to proceed?"  N=3 (Yes / always-allow / No) and the
//     genuine two-option N=2 (Yes / No). N=3 is tried first; the extra-options
//     guard keeps N=2 off a 3-option box.
//   * Edit  "Do you want to make this edit <file>?"  (footer present)
//   * Write "Do you want to create <file>?"          (footer present)
//   * WebFetch "Do you want to allow Claude to fetch this content?"
//     — renders NO footer at all, so requireFooter=false for this family.
//   * Workflow "Run a dynamic workflow?"  (footer present) -- option 1 is
//     "Yes, run it", the one family whose option 1 is not a bare "Yes".
// In ALL families option 1 is the once-only approval with the pointer on it;
// the bulk/persistent grant sits at option 2, which we never select.
// ---------------------------------------------------------------------------
struct AAVariant {
    QString id;
    QString phraseId;         // groups the N=2/N=3 shapes of one phrase
    QString questionPrefix;   // matched against the trimmed/normalized row
    int     optionCount = 0;
    QString opt1Label;        // exact bare approval label
    bool    requireFooter = true;
};

// Compile-time descriptor for the BUILT-IN variants. Kept as a POD table so the
// defaults stay greppable and cheap; the live set below is built from it and can
// then be replaced at runtime with the user's edited phrase list.
struct AAVariantDef {
    const char *id;
    const char *phraseId;
    const char *questionPrefix;
    int         optionCount;
    const char *opt1Label;
    bool        requireFooter;
};

// The phrase ids carry Claude Code's prefix, as every phrase id names its AI
// (AutoAnswerAi). A list saved before the prefixes existed holds the bare ids
// ("proceed"); the app gives them the prefix when it loads the list.
static const AAVariantDef kDefaultVariantDefs[] = {
    { "claude.bash.proceed.N=3", "claude.proceed",   "Do you want to proceed?",              3, "Yes", true  },
    { "claude.bash.proceed.N=2", "claude.proceed",   "Do you want to proceed?",              2, "Yes", true  },
    { "claude.edit",             "claude.edit",      "Do you want to make this edit",        3, "Yes", true  },
    { "claude.create",           "claude.create",    "Do you want to create",                3, "Yes", true  },
    // Write over an EXISTING file. Same Write-tool family as claude.create, so the
    // same option-1 label and footer requirement. Registered in both option-count
    // shapes because the box was reported only as text ("Do you want to overwrite
    // <path>?") with its option set uncaptured. Listing both is free -- the
    // extra-options guard rejects N=2 against a 3-option box, exactly as it already
    // disambiguates the two claude.bash.proceed entries.
    { "claude.overwrite.N=3",    "claude.overwrite", "Do you want to overwrite",             3, "Yes", true  },
    { "claude.overwrite.N=2",    "claude.overwrite", "Do you want to overwrite",             2, "Yes", true  },
    { "claude.webfetch",         "claude.webfetch",  "Do you want to allow Claude to fetch", 3, "Yes", false },
    // Claude Code's dynamic-workflow confirmation. Its option 1 is "Yes, run it",
    // NOT the bare "Yes" every other box uses -- which is why this shape was
    // silently unmatchable before opt1 became a PREFIX test (see rule 5 below).
    // Field-reported 2026-08-25: fires constantly while running heavy work, so
    // every workflow prompt was declined.
    { "claude.workflow",         "claude.workflow",  "Run a dynamic workflow?",              3, "Yes, run it", true },
};

// The other programs' phrases, in the order Settings lists the programs. Each
// is wording read off that program's own screen (dev-tests/prompt-screens), or
// the question a shipped rule of the daemon's list was measured against; none is
// guessed. Gemini CLI's tool and command prompts have no capture yet, so no
// phrase is shipped for them. Off as shipped: the person ticks what they want.
//
// `apart` is the phrase's setApart: the program sets a paragraph of its own
// between the question and the options -- Codex the tool's arguments, Gemini CLI
// and Antigravity CLI an explanation -- so the question is one paragraph
// further up than usual.
struct AAPhraseDef {
    const char *id;
    const char *text;
    bool        apart;
};

static const AAPhraseDef kOtherDefaultPhrases[] = {
    { "codex.tool",          "Allow the",                                   true  },
    { "codex.trust",         "Trust this folder?",                           false },
    { "gemini.trust",        "Do you trust the files in this folder?",       true  },
    { "copilot.command",     "Do you want to run this command?",             false },
    { "copilot.tool",        "Do you want to use this tool?",                false },
    { "copilot.trust",       "Do you trust the files in this folder?",       false },
    { "antigravity.command", "Run this command?",                            false },
    { "antigravity.tool",    "Allow calling this tool?",                     false },
    { "antigravity.trust",   "Do you trust the contents of this project?",   true  },
};

// The same table as app/qml/AiCatalog.js; keep the two in step.
static const AutoAnswerAi kAis[] = {
    { "claude",      "claude",  TAB_AI_CLAUDE,      "Claude Code",     true  },
    { "codex",       "codex",   TAB_AI_CODEX,       "Codex",           false },
    { "gemini",      "gemini",  TAB_AI_GEMINI,      "Gemini CLI",      false },
    { "copilot",     "copilot", TAB_AI_COPILOT,     "Copilot CLI",     false },
    { "antigravity", "agy",     TAB_AI_ANTIGRAVITY, "Antigravity CLI", false },
};

const AutoAnswerAi *autoAnswerAiOfId(const QString &id)
{
    const int dot = id.indexOf(QLatin1Char('.'));
    if (dot <= 0) return nullptr;
    const QString prefix = id.left(dot);
    for (const AutoAnswerAi &ai : kAis)
        if (prefix == QLatin1String(ai.prefix)) return &ai;
    return nullptr;
}

const AutoAnswerAi *autoAnswerAiOfProgram(const QString &program)
{
    for (const AutoAnswerAi &ai : kAis)
        if (program == QLatin1String(ai.process)) return &ai;
    return nullptr;
}

// Whether the prompt path in a tab running `ai` takes a phrase with this id:
// its own, and one that names no AI.
static bool aaPhraseFits(const QString &id, const AutoAnswerAi &ai)
{
    const AutoAnswerAi *own = autoAnswerAiOfId(id);
    return !own || own == &ai;
}

static AAVariant aaFromDef(const AAVariantDef &d)
{
    AAVariant v;
    v.id             = QString::fromLatin1(d.id);
    v.phraseId       = QString::fromLatin1(d.phraseId);
    v.questionPrefix = QString::fromLatin1(d.questionPrefix);
    v.optionCount    = d.optionCount;
    v.opt1Label      = QString::fromLatin1(d.opt1Label);
    v.requireFooter  = d.requireFooter;
    return v;
}

/// The LIVE variant set the matcher walks. Seeded from the built-ins and
/// replaceable via setAutoAnswerPhrases() once the user has edited the list.
static QVector<AAVariant> &aaVariants()
{
    static QVector<AAVariant> v;
    if (v.isEmpty())
        for (const AAVariantDef &d : kDefaultVariantDefs)
            v.append(aaFromDef(d));
    return v;
}

QVector<AutoAnswerPhrase> autoAnswerDefaultPhrases()
{
    // Derived from the built-in descriptor table rather than hand-listed, so a
    // variant added there can never go missing from the settings list. Table
    // order is display order; the N=2/N=3 pairs collapse to one shared phrase.
    QVector<AutoAnswerPhrase> out;
    for (const AAVariantDef &d : kDefaultVariantDefs) {
        const QString pid = QString::fromLatin1(d.phraseId);
        bool seen = false;
        for (const AutoAnswerPhrase &p : out)
            if (p.id == pid) { seen = true; break; }
        if (seen) continue;
        AutoAnswerPhrase p;
        p.id = pid;
        p.text = QString::fromLatin1(d.questionPrefix);
        p.defaultEnabled = true;
        out.append(p);
    }
    for (const AAPhraseDef &d : kOtherDefaultPhrases) {
        AutoAnswerPhrase p;
        p.id = QString::fromLatin1(d.id);
        p.text = QString::fromLatin1(d.text);
        p.defaultEnabled = false;
        p.setApart = d.apart;
        out.append(p);
    }
    return out;
}

/// The live phrase list as the app last set it -- every phrase, whichever AI
/// it is for -- which autoAnswerPhrasesOf reads. Until the app has set it
/// (aaPhrasesSet), the defaults stand in; an empty list it set means none.
static QVector<AutoAnswerPhrase> &aaPhrases()
{
    static QVector<AutoAnswerPhrase> v;
    return v;
}

static bool &aaPhrasesSet()
{
    static bool set = false;
    return set;
}

// ===========================================================================
// Row helpers (row-local, exactly like the daemon; operate on the emulator's
// already-resolved full-width rows).
// ===========================================================================

// Collapse runs of blanks to a single space and trim; return the normalized row.
static QString normRow(const QString &raw)
{
    QString out;
    out.reserve(raw.size());
    bool pendingSpace = false;
    bool seen = false;
    for (int i = 0; i < raw.size(); ++i) {
        const QChar cp = raw.at(i);
        if (cp == QLatin1Char(' ') || cp.unicode() == 0) {
            if (seen) pendingSpace = true;
            continue;
        }
        if (pendingSpace) { out.append(QLatin1Char(' ')); pendingSpace = false; }
        out.append(cp);
        seen = true;
    }
    return out;
}

static bool asciiStartsWith(const QString &row, const QString &prefix);

static bool asciiStartsWith(const QString &row, const char *prefix)
{
    int i = 0;
    for (; prefix[i]; ++i) {
        if (i >= row.size()) return false;
        if (row.at(i) != QLatin1Char(prefix[i])) return false;
    }
    return true;
}

static bool asciiStartsWith(const QString &row, const QString &prefix)
{
    return asciiStartsWith(row, prefix.toLatin1().constData());
}

/// Replace the live variant set from the user's phrase list.
///
/// A built-in phrase keeps the flags its box actually needs -- option count,
/// option-1 label, and whether a footer must have rendered (WebFetch draws
/// none) -- so editing its TEXT retunes the match without losing those. Only
/// the prefix is taken from the caller.
///
/// A phrase with no built-in counterpart is registered in BOTH the 3-option and
/// 2-option shapes with a bare "Yes" and a required footer. That covers the box
/// layouts Claude actually renders without asking the user for internals they
/// cannot see, and requiring the footer keeps a half-drawn box from matching --
/// deliberately stricter than WebFetch's built-in exemption, which is not
/// extended to user rules.
///
/// Enablement is NOT applied here: the matcher keeps knowing every phrase, and
/// each session filters by its own enabled set (see KSession::runAutoAnswerScan).
///
/// Only a phrase for Claude Code, or one that names no AI, becomes a variant:
/// the other programs' phrases go to the prompt path (autoAnswerPhrasesOf),
/// where their setApart means something.
void setAutoAnswerPhrases(const QVector<AutoAnswerPhrase> &phrases)
{
    QVector<AutoAnswerPhrase> kept;
    QVector<AAVariant> next;
    for (const AutoAnswerPhrase &p : phrases) {
        if (p.text.trimmed().isEmpty())
            continue;                       // a blank prefix would match everything
        kept.append(p);
        const AutoAnswerAi *ai = autoAnswerAiOfId(p.id);
        if (ai && !ai->claude)
            continue;
        bool builtin = false;
        for (const AAVariantDef &d : kDefaultVariantDefs) {
            if (QString::fromLatin1(d.phraseId) != p.id) continue;
            builtin = true;
            AAVariant v = aaFromDef(d);
            v.questionPrefix = p.text;      // honour an edited prefix
            next.append(v);
        }
        if (builtin)
            continue;
        for (int n : {3, 2}) {              // N=3 first: the extra-options guard
            AAVariant v;                    // rejects N=2 against a 3-option box
            v.id             = p.id + QStringLiteral(".N=") + QString::number(n);
            v.phraseId       = p.id;
            v.questionPrefix = p.text;
            v.optionCount    = n;
            v.opt1Label      = QStringLiteral("Yes");
            v.requireFooter  = true;
            next.append(v);
        }
    }
    // The other programs' phrases take effect whatever Claude Code's list
    // holds: the refusal below to leave the structural detector empty is
    // Claude Code's alone. Before, a list without a Claude Code phrase left the
    // others as they were, and a phrase the person narrowed kept its old text.
    aaPhrases() = kept;
    aaPhrasesSet() = true;
    if (next.isEmpty())
        return;                             // never leave the matcher with nothing
    aaVariants() = next;
}

QVector<AutoAnswerPhrase> autoAnswerPhrasesOf(const AutoAnswerAi &ai)
{
    const QVector<AutoAnswerPhrase> all = aaPhrasesSet() ? aaPhrases() : autoAnswerDefaultPhrases();
    QVector<AutoAnswerPhrase> out;
    for (const AutoAnswerPhrase &p : all)
        if (aaPhraseFits(p.id, ai))
            out.append(p);
    return out;
}

bool autoAnswerRemoteLogin(const QString &program)
{
    return !program.isEmpty() && is_remote_login_program(program.toUtf8().constData());
}

QVector<AutoAnswerPhrase> autoAnswerRemotePhrases()
{
    QVector<AutoAnswerPhrase> out;
    QSet<QString> seen;   // a phrase that names no AI fits every one of them
    for (const AutoAnswerAi &ai : kAis) {
        if (ai.claude) continue;
        for (const AutoAnswerPhrase &p : autoAnswerPhrasesOf(ai)) {
            if (seen.contains(p.id)) continue;
            seen.insert(p.id);
            out.append(p);
        }
    }
    return out;
}

// `s` without the glyphs a program animates at the start of a row -- bullets
// that blink, spinners that turn -- and with every run of spaces made one, so
// a repaint of the same prompt reads the same.
static QString aaStableText(QString s)
{
    static const QString kAnimated = QStringLiteral("•◦●○◉◌·∙✻✳✶✢✽✦✧⠋⠙⠹⠸⠼⠴⠦⠧⠇⠏");
    for (const QChar c : kAnimated)
        s.remove(c);
    return s.simplified();
}

static bool &aaMcp()
{
    static bool on = true;
    return on;
}

void setAutoAnswerMcp(bool on) { aaMcp() = on; }
bool autoAnswerMcp() { return aaMcp(); }

bool autoAnswerPromptOnScreen(const QString &screen)
{
    PromptBlock block;
    return find_prompt(screen.toStdString(), block);
}

static int firstInkCol(const QString &raw);

// Where a row's text starts, past a box's side border; -1 for a blank row.
static int aaTextCol(const QString &row)
{
    int i = firstInkCol(row);
    if (i >= 0 && row.at(i).unicode() == 0x2502) {   // │
        ++i;
        while (i < row.size() && (row.at(i) == QLatin1Char(' ') || row.at(i).unicode() == 0)) ++i;
        if (i >= row.size()) return -1;
    }
    return i;
}

// Where the label of an option row starts, past its pointer when `pointed` and
// its number ("1. ") when there is one.
static int aaLabelCol(const QString &row, bool pointed)
{
    int i = aaTextCol(row);
    if (i < 0) return -1;
    if (pointed) {
        ++i;
        while (i < row.size() && row.at(i) == QLatin1Char(' ')) ++i;
    }
    int j = i;
    while (j < row.size() && row.at(j).isDigit()) ++j;
    if (j > i && j < row.size() && row.at(j) == QLatin1Char('.')) {
        i = j + 1;
        while (i < row.size() && row.at(i) == QLatin1Char(' ')) ++i;
    }
    return i;
}

// A row of key hints starts with a key: "Esc to cancel · Tab to amend",
// "enter continue · esc back", "↑/↓ to navigate · enter to select".
static bool aaKeyHintRow(const QString &row)
{
    const int i = aaTextCol(row);
    if (i < 0) return false;
    const ushort c = row.at(i).unicode();
    if (c >= 0x2190 && c <= 0x2193) return true;     // ← ↑ → ↓
    int j = i;
    while (j < row.size() && row.at(j).isLetter()) ++j;
    if (j < row.size() && row.at(j) != QLatin1Char(' ')) return false;
    const QString key = row.mid(i, j - i).toLower();
    return key == QLatin1String("enter") || key == QLatin1String("esc") || key == QLatin1String("tab");
}

AutoAnswerPromptMatch matchAutoAnswerPrompt(const QString &screen,
                                            const QVector<AutoAnswerPhrase> &phrases,
                                            const QSet<QString> &armed)
{
    AutoAnswerPromptMatch out;
    const std::string text = screen.toStdString();
    PromptBlock block;
    if (!find_prompt(text, block))
        return out;
    out.prompt = true;
    out.pointerOnFirst = block.pointed == 0;
    if (!block.options.empty())   // runs of spaces made one: Codex sets a description column after the label
        out.option = QString::fromStdString(block.options.front().label).simplified();
    bool apart = false;           // how the phrase found reads the question, for the key below
    for (const AutoAnswerPhrase &p : phrases) {
        if (p.text.trimmed().isEmpty()) continue;
        if (!question_contains(text, block, p.text.toStdString(), p.setApart)) continue;
        if (!armed.contains(p.id)) {
            if (out.unarmedPhraseId.isEmpty()) {
                out.unarmedPhraseId = p.id;
                apart = p.setApart;
            }
            continue;
        }
        out.phraseId = p.id;
        out.unarmedPhraseId.clear();
        out.matched = out.pointerOnFirst;
        apart = p.setApart;
        break;
    }
    // The one-shot latch key: the question as the phrase found reads it, then
    // the option lines. Codex shows the same options for every tool call, so the
    // options alone would take a second call for the one just answered and
    // leave it waiting; its tool phrase reads one paragraph further up (setApart),
    // where the tool's arguments are, so each call keys apart. A phrase that
    // reads only the question keys only on it: the paragraph over a plain
    // question is the program's own output, a status or a timer may repaint
    // there while the prompt waits, and a key that changed with it would answer
    // one prompt twice.
    out.signature = aaStableText(QString::fromStdString(question_text(text, block, apart)))
                    + QLatin1Char('\n') + QString::fromStdString(block.signature);
    // Its rows, for a remote login's cursor test: from the first option down to
    // the last row that is an option or indented as one's wrapped label is -- at
    // least as deep as that label -- then key hint rows within three rows under
    // it, past blank rows only. Anything else under the options is not the
    // prompt's: the far end's shell line, say, which find_prompt can take for a
    // wrapped option.
    const QStringList lines = screen.split(QLatin1Char('\n'));
    out.firstRow = int(block.first_line);
    out.lastRow = out.firstRow;
    if (out.firstRow >= lines.size())
        return out;
    const bool pointedFirst = block.pointed == 0;
    int labelCol = aaLabelCol(lines.at(out.firstRow), pointedFirst);
    const int listCol = block.numbered ? -1 : labelCol;   // an unnumbered list's options start here
    for (int i = out.firstRow + 1; i <= int(block.last_line) && i < lines.size(); ++i) {
        const QString &row = lines.at(i);
        const int col = aaTextCol(row);
        int numEnd = col;
        while (numEnd >= 0 && numEnd < row.size() && row.at(numEnd).isDigit()) ++numEnd;
        const bool option = block.numbered
                                ? numEnd > col && numEnd < row.size() && row.at(numEnd) == QLatin1Char('.')
                                : col == listCol;
        if (option)
            labelCol = aaLabelCol(row, false);
        else if (col < labelCol)
            break;
        out.lastRow = i;
    }
    const int optionsEnd = out.lastRow;
    for (int i = optionsEnd + 1; i < lines.size() && i <= optionsEnd + 3; ++i) {
        if (aaTextCol(lines.at(i)) < 0) continue;
        if (!aaKeyHintRow(lines.at(i))) break;
        out.lastRow = i;
    }
    return out;
}

bool autoAnswerKeyHintRow(const QString &row)
{
    return aaKeyHintRow(row);
}

bool autoAnswerCursorAtPrompt(const QVector<QString> &rows, int firstRow, int lastRow,
                              int cursorRow, bool remoteClaudeBox)
{
    if (firstRow < 0 || cursorRow < 0)
        return false;
    // Above the prompt: a Claude Code box's in a remote login only. A Windows
    // host's ConPTY parks the cursor anywhere above the box, so where it sits
    // there says nothing.
    if (cursorRow < firstRow)
        return remoteClaudeBox;
    if (cursorRow <= lastRow)
        return true;
    for (int i = lastRow + 1; i <= cursorRow && i < rows.size(); ++i)
        for (const QChar c : rows.at(i))
            if (c.unicode() != 0 && c.unicode() != 0x20)
                return false;
    return true;
}

// First inked (non-blank) column of a RAW row, or -1 if the row is blank. Used
// to confirm a continuation row is indented DEEPER than its option row.
// Max wrapped rows one option's label may span. Generous: option 2 embeds the
// entire command being approved, which wraps arbitrarily on long one-liners.
static constexpr int kMaxContinuationRows = 24;

// The row Claude Code draws under the options when the box is too short for
// its whole command: "↑ 10 more lines", at the options' own column. It ends the
// option set as a blank row does, and the footer follows it.
static bool isMoreLinesRow(const QString &nr)
{
    static const QRegularExpression re(QStringLiteral("^[↑↓] \\d+ more lines?$"));
    return re.match(nr).hasMatch();
}

// How far below the question the option block may start. The dynamic-workflow
// box puts ~15 rows of description in between; 40 leaves headroom without
// letting a scan wander into an unrelated box further down the grid.
static constexpr int kMaxQuestionToOptionRows = 40;

static int firstInkCol(const QString &raw)
{
    for (int i = 0; i < raw.size(); ++i) {
        const QChar cp = raw.at(i);
        if (cp != QLatin1Char(' ') && cp.unicode() != 0) return i;
    }
    return -1;
}

// The box footer ("Esc to cancel · Tab to amend · …"). Same heuristic both
// closes the option walk and proves the full box drew.
static bool isFooterRow(const QString &norm)
{
    return norm.contains(QLatin1String("Esc")) &&
           norm.contains(QLatin1String("cancel"));
}

struct ParsedOption { bool ok = false; bool pointer = false; int num = 0; QString label; };

// Parse a normalized option row of the shape "[❯ ]N. <label>" (the space after
// "N." is optional — 2.1.199 sometimes renders "N.<label>" with only SGR between).
static ParsedOption parseOption(const QString &row)
{
    ParsedOption po;
    int i = 0;
    const int n = row.size();
    if (i < n && row.at(i) == QChar(GLYPH_POINTER)) {
        po.pointer = true;
        ++i;
        if (i < n && row.at(i) == QLatin1Char(' ')) ++i;
    }
    int num = 0;
    bool any = false;
    while (i < n && row.at(i) >= QLatin1Char('0') && row.at(i) <= QLatin1Char('9')) {
        num = num * 10 + (row.at(i).unicode() - '0'); any = true; ++i;
    }
    if (!any) return po;
    if (i >= n || row.at(i) != QLatin1Char('.')) return po;
    ++i;
    if (i < n && row.at(i) == QLatin1Char(' ')) ++i;
    po.num = num;
    po.label = row.mid(i);
    po.ok = true;
    return po;
}

static quint32 fnv1a(const QString &s)
{
    const QByteArray b = s.toUtf8();
    quint32 h = 2166136261u;
    for (unsigned char c : b) { h ^= c; h *= 16777619u; }
    return h;
}

// ===========================================================================
// Structural matcher
// ===========================================================================

// Try ONE variant with its question already located at row `qrow`. Returns true
// and fills `out` on a full structural match. (Ports the daemon recognizer's
// per-variant match.)
static bool matchVariantAtRow(const QVector<QString> &rows, int qrow,
                              const AAVariant &v, AutoAnswerMatch &out,
                              AutoAnswerDiag *diag = nullptr)
{
    const int nrows = rows.size();

    // record the first predicate that rejects this candidate,
    // then return false unchanged. Behaviour is identical to a bare `return
    // false;` — this only names the failure for the log. Revert: restore each
    auto aaFail = [&](const char *why) -> bool {
        if (diag) {
            if (diag->failReason.isEmpty())
                diag->failReason = QString::fromLatin1(why);
            // every variant's own verdict, so a box rejected by
            // different predicates across variants is fully described.
            diag->attempts.append(v.id + QLatin1Char(':') + QLatin1String(why));
        }
        return false;
    };

    // (1) OPTIONAL box-top rule. Most families draw a full-width U+2500 rule
    // above the question, but the genuine two-option "malformed command" / "command
    // too long" box renders NO top rule at all (verified from the live grid). The
    // rule is therefore NON-GATING — its absence must NOT reject the match. The
    // remaining predicates below (the family question prefix, the U+276F pointer
    // resting on option 1 whose label is the bare once-only "Yes", the exact
    // ordered option set, the prohibited-token reject on option 1, and the
    // per-family footer) already form a Claude-specific, misfire-safe signature;
    // the rule was incidental. (The old aaFail("rule_above") gate — and the
    // GLYPH_RULE / ruleGlyphCount helper it used — are intentionally gone; the
    // captured contextRows still show any rule above the question for validation.)

    // (2)(3)(4) The complete ordered option set below the question. A long
    // dynamic label (path/cwd/commands) wraps onto CONTINUATION rows (one indent
    // deeper, no number, no pointer); absorb each option's continuations into its
    // label so the prohibited-token check covers the FULL label. (The per-box
    // latch key / regionHash is built separately AFTER the walk — see below.)
    int pointerCount = 0;
    int row = qrow + 1;

    // Locate the option block. It does NOT always begin on the row after the
    // question: the dynamic-workflow box renders a quoted prompt, a "phases"
    // list and a usage note in between, so anchoring at qrow+1 hit a BLANK row
    // and rejected with option_rows before any other rule ran. Field-reported
    // 2026-08-25.
    //
    // Scan down for option 1. Prefer the row that carries the POINTER, because
    // the description contains its own decoy numbering -- "1. Refute /
    // 2. Alternatives / 3. Synthesize" parses as a perfectly good option set but
    // has no pointer on it. Taking the pointered row skips the decoy without
    // needing to understand it.
    //
    // A pointerless "1." is remembered as a fallback so a box whose pointer
    // genuinely rests on the wrong option still reports "pointer" (the precise
    // reason) rather than a vague option_rows.
    {
        int firstNumbered = -1;
        int probe = row;
        for (int seen = 0; probe < nrows && seen < kMaxQuestionToOptionRows; ++probe, ++seen) {
            const ParsedOption p0 = parseOption(normRow(rows.at(probe)));
            if (!p0.ok || p0.num != 1) continue;
            if (p0.pointer) break;                       // the live option block
            if (firstNumbered < 0) firstNumbered = probe; // decoy or misplaced pointer
        }
        if (probe < nrows && parseOption(normRow(rows.at(probe))).pointer)
            row = probe;
        else if (firstNumbered >= 0)
            row = firstNumbered;
        else
            return aaFail("option_rows");
    }
    // The first optionCount options must be there; any further ones ("4. ...", as
    // Claude Code 2.1.28x adds) are read the same way. What is answered is option
    // 1 alone, so their number does not matter: the pointer still has to be on
    // option 1 and nowhere else.
    for (int k = 1; ; ++k) {
        if (k > v.optionCount) {
            if (row >= nrows) break;
            const ParsedOption next = parseOption(normRow(rows.at(row)));
            if (!next.ok || next.num != k) break;
        }
        if (row >= nrows) return aaFail("option_rows");
        const QString nr = normRow(rows.at(row));
        ParsedOption po = parseOption(nr);
        if (!po.ok || po.num != k) return aaFail("option_rows");
        const int optCol = firstInkCol(rows.at(row));
        if (po.pointer) ++pointerCount;
        QString label = po.label;
        if (k == 1) {
            if (!po.pointer) return aaFail("pointer");   // (4) pointer on opt 1
            // (5) Option 1 must be an affirmative: its label STARTS WITH "Yes".
            // Was an exact match against v.opt1Label, which made every box whose
            // option 1 carries a suffix unmatchable -- "Yes, run it" on the
            // dynamic-workflow prompt being the case that surfaced it.
            //
            // Safe because of WHERE the pointer must be, not because of the text:
            // rules (4) above and pointerCount below pin the selection to option
            // 1, and Claude puts the one-off approval at option 1 and the
            // persistent grant at option 2 (see the note above
            // one-off approval at option 1 and the standing grant at option 2.
            // We send "1", so we take the one-off.
            //
            // ACCEPTED TRADE-OFF, decided deliberately: this no longer rejects an
            // option 1 that itself carries a standing grant. No such box exists
            // today; if one ever ships ("1. Yes, and don't ask again"), auto-answer
            // would take it, and this rule is where to add the guard back.
            if (!po.label.startsWith(QLatin1String("Yes"))) return aaFail("opt1_label");
        }
        ++row;
        // Absorb wrapped continuation rows belonging to option k. A blank row or
        // the footer closes the option set; a numbered row is the next option; a
        // continuation must be indented deeper than its option column; no option
        // may spill past 4 continuation rows (runaway guard, fail closed).
        int cont = 0;
        while (row < nrows) {
            const QString cr = normRow(rows.at(row));
            if (cr.isEmpty()) break;
            if (parseOption(cr).ok) break;
            if (isFooterRow(cr)) break;
            if (isMoreLinesRow(cr)) break;
            if (firstInkCol(rows.at(row)) <= optCol) return aaFail("continuation_indent");
            // Runaway guard only -- the REAL terminators are checked above (blank
            // row, next numbered option, footer). The old cap of 4 was tuned
            // against short commands and failed closed on Claude's option 2,
            // "Yes, and don't ask again for: <command>", which embeds the FULL
            // command: a long PowerShell one-liner wraps to 6+ rows and killed
            // the whole match. Field-confirmed 2026-08-22 (auto-answer-diag.log:
            // both variants failing "continuation" on a 6-row wrap).
            if (++cont > kMaxContinuationRows) return aaFail("continuation_overflow");
            label += QLatin1Char(' ');
            label += cr;
            ++row;
        }
        // (5b) REMOVED. This rejected option 1 when its label contained a
        // persistent-grant token ("don't ask again", "for this session", ...).
        // It contradicts rule (5)'s prefix test above and would have kept
        // rejecting legitimate suffixed labels. Rationale for dropping it rather
        // than narrowing it is recorded at rule (5).
    }
    if (pointerCount != 1) return aaFail("pointer");   // (4) exactly one pointer

    // A numbered row out of order right after the options (a "5." after "3.") is
    // not this box any more: fail closed.
    if (row < nrows && parseOption(normRow(rows.at(row))).ok) return aaFail("extra_options");

    // (extra) The footer must have rendered within a couple rows of the last
    // consumed row — proves the FULL box drew (defeats a mid-repaint partial
    // set). WebFetch renders no footer, so requireFooter=false skips this.
    int lastRow = row - 1;   // last option / continuation row
    bool footer = false;
    for (int r = row; r < nrows && r <= row + 2; ++r) {
        if (isFooterRow(normRow(rows.at(r)))) { footer = true; lastRow = r; break; }
    }
    if (v.requireFooter && !footer) return aaFail("footer");

    // Per-box latch key (regionHash). The driver's one-shot latch stays engaged
    // while m_aaLatchHash == regionHash, so this key MUST differ between two boxes
    // that approve DIFFERENT commands. Bash's generic two-option box renders the
    // IDENTICAL text ("Do you want to proceed?" / "1. Yes" / "2. No") for every
    // command, so a key over only the question + options COLLIDES across distinct
    // prompts — the second box would be wrongly latched and never get its "1" (it
    // hangs). Fold in the COMMAND-CONTEXT rows above the question (the command
    // preview + any "Command contains…"/"too long…" warning) down THROUGH the last
    // option/footer row. That span is STATIC while a box waits — only the todo/
    // status/spinner area BELOW the options repaints, which we deliberately exclude
    // — so the SAME waiting box still hashes identically (answer-once dedup intact)
    // while a DIFFERENT command hashes differently (fires).
    QString region;
    for (int r = qMax(0, qrow - kRegionContextRows); r <= lastRow; ++r) {
        region += normRow(rows.at(r));
        region += QLatin1Char('\n');
    }

    out.matched     = true;
    out.variantId   = v.id;
    out.phraseId    = v.phraseId;
    out.opt1Label   = v.opt1Label;
    out.regionHash  = fnv1a(region);
    out.questionRow = qrow;
    out.lastRow     = lastRow;
    out.footerRow   = footer ? lastRow : -1;
    return true;
}

AutoAnswerMatch detectAutoAnswerPrompt(const QVector<QString> &rows,
                                       AutoAnswerDiag *diag)
{
    AutoAnswerMatch out;

    // snapshot the raw grid rows around a candidate question
    // (rule above through footer below) so the log shows EXACTLY what the
    // emulator grid holds — spacing, indent, and the ❯/─ glyphs verbatim.
    auto aaCapture = [&](int qr, const AAVariant &vv) {
        if (!diag) return;
        diag->questionPrefix  = vv.questionPrefix;
        diag->candidateRow    = qr;
        diag->failReason.clear();
        diag->contextRows.clear();
        const int nrows = static_cast<int>(rows.size());
        const int from  = qMax(0, qr - 6);
        const int to    = qMin(nrows - 1, qr + 10);
        diag->contextStartRow = from;
        for (int r = from; r <= to; ++r)
            diag->contextRows.append(rows.at(r));
    };

    // Bottom-up: lock onto the LOWEST (live) box if a stale one is also on the
    // visible grid. The caller's bottom-anchor guard is the second line of
    // defence against a scrolled-up box.
    for (int qrow = rows.size() - 1; qrow >= 0; --qrow) {
        const QString nq = normRow(rows.at(qrow));
        for (const AAVariant &v : aaVariants()) {
            if (!asciiStartsWith(nq, v.questionPrefix)) continue;

            // the bottom-most prefix-bearing row is the
            // candidate we diagnose on a no-match. Capture it (and let the
            // first variant tried there record its failReason via `diag`); a
            // later successful row re-captures below, overwriting this.
            // capture the bottom-most prefix-bearing row once (for
            // the context rows) but pass `diag` to EVERY attempt so each variant
            // records its own failing predicate.
            if (diag && diag->candidateRow < 0) aaCapture(qrow, v);

            if (matchVariantAtRow(rows, qrow, v, out, diag)) {
                aaCapture(qrow, v);   // describe the box that actually matched
                QString screen;
                for (const QString &row : rows)
                    screen += row + QLatin1Char('\n');
                out.mcpTool = claude_mcp_tool_box(screen.toStdString(), static_cast<size_t>(qrow));
                return out;           // out.matched == true
            }
        }
    }

    // NO row matched any known question prefix. That is the state a
    // brand-new or reworded Claude Code box produces, and the one the old diag
    // was blind to (candidateRow stays -1, contextRows stays empty). Capture the
    // tail of the visible content so the unrecognised box itself is in the log.
    if (diag && diag->candidateRow < 0) {
        int lastInk = -1;
        for (int r = rows.size() - 1; r >= 0; --r) {
            const QString n = normRow(rows.at(r));
            if (!n.trimmed().isEmpty()) { lastInk = r; break; }
        }
        if (lastInk >= 0) {
            const int from = qMax(0, lastInk - 13);
            diag->contextStartRow = from;
            for (int r = from; r <= lastInk; ++r)
                diag->contextRows.append(rows.at(r));
        }
    }
    return out;   // matched == false
}

bool autoAnswerQuestionGone(const QVector<QString> &rows)
{
    if (rows.isEmpty()) return false;   // nothing was read: no evidence either way
    // The same test detectAutoAnswerPrompt opens every candidate with.
    for (const QString &row : rows) {
        const QString nq = normRow(row);
        for (const AAVariant &v : aaVariants())
            if (asciiStartsWith(nq, v.questionPrefix)) return false;
    }
    return true;
}

// ===========================================================================
// Claude Code's folder-trust question
// ===========================================================================

// Its words, as 2.1.318 draws them (captured from a PTY) and 2.1.332's
// TrustDialog still has them. The rows from the question down to the options,
// read as one line, must be these exactly: a box that also lists a hook, an MCP
// server, a tool permission or anything else the folder sets up for itself is
// the person's to read, and so is one reworded in a later release.
static const char kTrustTitle[]     = "Accessing workspace:";
static const char kTrustQuestion[]  = "Quick safety check:";
static const char kTrustText[]      =
    "Quick safety check: Is this a project you created or one you trust? (Like your own code, a "
    "well-known open source project, or work from your team). If not, take a moment to review what's "
    "in this folder first. Claude Code'll be able to read, edit, and execute files here.";
static const char kTrustHomeText[]  = " This is your home folder, so Yes lasts for this session only.";
static const char kTrustGuideText[] = " Security guide";
static const char kTrustNo[]        = "No, exit";
static const char kTrustYes[]       = "Yes, I trust this folder";

// How far above the question the box's title may be: the folder's path is
// between them, on as many rows as it wraps to.
static constexpr int kTrustTitleRows = 12;
// How far under "No, exit" the key hints may be: past "Yes, I trust this
// folder" and at most two blank rows.
static constexpr int kTrustOptionToFooterRows = 4;

// The label of a normalized option row, without its pointer, and whether it had one.
static QString trustOptionLabel(const QString &norm, bool &pointed)
{
    pointed = norm.startsWith(QChar(GLYPH_POINTER));
    return pointed ? norm.mid(1).trimmed() : norm;
}

ClaudeTrustMatch detectClaudeTrustPrompt(const QVector<QString> &rows)
{
    ClaudeTrustMatch out;
    const int nrows = rows.size();
    for (int r = nrows - 1; r >= 0 && out.questionRow < 0; --r)
        if (asciiStartsWith(normRow(rows.at(r)), kTrustQuestion))
            out.questionRow = r;
    if (out.questionRow < 0)
        return out;
    out.shown = true;
    const int qrow = out.questionRow;
    const auto fail = [&out](const char *why) -> ClaudeTrustMatch {
        out.failReason = QString::fromLatin1(why);
        return out;
    };

    // The box's title, above the folder's path.
    int titleRow = -1;
    for (int r = qrow - 1; r >= 0 && r >= qrow - kTrustTitleRows && titleRow < 0; --r)
        if (normRow(rows.at(r)) == QLatin1String(kTrustTitle))
            titleRow = r;
    if (titleRow < 0)
        return fail("title");
    // Between the title and the question the folder's path alone: one run of
    // rows with ink, on as many rows as the path wraps to, blank rows around it
    // only. A second run -- a warning about the folder, set apart from the path
    // -- is not the box as drawn for a folder that sets up nothing of its own.
    int runs = 0;
    for (int r = titleRow + 1; r < qrow; ++r)
        if (!normRow(rows.at(r)).isEmpty() && (r == titleRow + 1 || normRow(rows.at(r - 1)).isEmpty()))
            ++runs;
    if (runs != 1)
        return fail("above_question");

    // Down to the first option row -- one with the pointer, or one of the two
    // labels -- every row with ink read as one line. Read across blank rows, so
    // a box drawn without its gaps (one taller than the screen) reads the same.
    QString text;
    int optRow = -1;
    for (int r = qrow; r < nrows && r <= qrow + kMaxQuestionToOptionRows; ++r) {
        const QString n = normRow(rows.at(r));
        if (r > qrow && (n.startsWith(QChar(GLYPH_POINTER)) || n == QLatin1String(kTrustNo)
                         || n == QLatin1String(kTrustYes))) {
            optRow = r;
            break;
        }
        if (n.isEmpty())
            continue;
        if (!text.isEmpty())
            text += QLatin1Char(' ');
        text += n;
    }
    if (optRow < 0)
        return fail("option_rows");
    const QString plain = QLatin1String(kTrustText) + QLatin1String(kTrustGuideText);
    const QString home = QLatin1String(kTrustText) + QLatin1String(kTrustHomeText)
                         + QLatin1String(kTrustGuideText);
    if (text != plain && text != home)
        return fail("text");

    // "No, exit" then "Yes, I trust this folder", unnumbered, in one column, the
    // pointer on one of them.
    if (optRow + 1 >= nrows)
        return fail("options");
    bool noPointed = false, yesPointed = false;
    const QString no = trustOptionLabel(normRow(rows.at(optRow)), noPointed);
    const QString yes = trustOptionLabel(normRow(rows.at(optRow + 1)), yesPointed);
    if (no != QLatin1String(kTrustNo) || yes != QLatin1String(kTrustYes))
        return fail("options");
    if (noPointed == yesPointed)
        return fail("pointer");
    if (aaLabelCol(rows.at(optRow), noPointed) != aaLabelCol(rows.at(optRow + 1), yesPointed))
        return fail("option_column");

    // The key hints next, past blank rows only ("Enter to confirm · Esc to
    // cancel"; not "Press Esc again to exit", shown after one Esc), and nothing
    // with ink under them: the box is the live bottom of the screen.
    int footer = -1;
    for (int r = optRow + 2; r < nrows && r <= optRow + kTrustOptionToFooterRows; ++r) {
        const QString n = normRow(rows.at(r));
        if (n.isEmpty())
            continue;
        if (isFooterRow(n) && aaKeyHintRow(rows.at(r)))
            footer = r;
        break;
    }
    if (footer < 0)
        return fail("footer");
    for (int r = footer + 1; r < nrows; ++r)
        if (!normRow(rows.at(r)).isEmpty())
            return fail("below_footer");

    // The latch key: the box's ink from its title, the folder's path under it,
    // down through the footer, without blanks or the pointer -- the same box
    // whichever option it points at and however Claude Code wraps it to the
    // screen's width, so a resize does not make a box already dealt with look
    // new. Never 0, which KSession reads as no box.
    QString ink;
    for (int r = titleRow; r <= footer; ++r)
        for (const QChar c : rows.at(r))
            if (!c.isSpace() && c != QChar(GLYPH_POINTER))
                ink += c;
    out.matched = true;
    out.onYes = yesPointed;
    out.lastRow = footer;
    out.hash = fnv1a(ink);
    if (out.hash == 0)
        out.hash = 1;
    return out;
}

ClaudeTrustStep claudeTrustStep(const ClaudeTrustState &state, const ClaudeTrustLook &look)
{
    ClaudeTrustStep step;
    step.next = state;
    const ClaudeTrustMatch &box = look.box;
    const qint64 now = qMax<qint64>(look.now, 1);   // 0 stands for none in the state
    const auto act = [&step](ClaudeTrustStep::Action action, const QString &reason = QString()) {
        step.action = action;
        step.reason = reason;
        return step;
    };
    const auto wait = [&step](qint64 ms) {
        step.action = ClaudeTrustStep::Wait;
        step.waitMs = ms;
        return step;
    };

    // The question has left the screen: the next one is answered, even one that
    // reads the same. An Up still waiting for its look can no longer be checked.
    if (!box.shown) {
        const bool upUnchecked = state.keyAt != 0 && state.keyUp;
        step.next.hash = 0;
        step.next.keyAt = 0;
        step.next.keyUp = false;
        step.next.upAfter.clear();
        if (upUnchecked)
            return act(ClaudeTrustStep::Decline,
                       QStringLiteral("up_not_verified question_gone after=") + state.upAfter);
        return step;
    }

    // The look after a key. Return goes only to the same box with the pointer
    // moved onto the yes -- by the Down: no key of the person's has come since --
    // and not long after it. Anything else leaves the box to the person, the
    // latch kept.
    if (state.keyAt != 0) {
        const bool sameBox = box.matched && box.hash == state.hash;
        const bool typedSince = look.typedAt != 0 && look.typedAt >= state.keyAt;
        // Where the key was to put the pointer: on the yes after the Down, back
        // on "No, exit" after the Up.
        const bool moved = sameBox && box.onYes != state.keyUp;
        // The key's redraw not on screen yet -- a look can come before it, started
        // by other output or by a look asked for earlier: look again once the
        // time is up, unless that redraw starts one first.
        if (sameBox && !moved && !typedSince && now - state.keyAt < kClaudeTrustStepMs)
            return wait(state.keyAt + kClaudeTrustStepMs - now);

        step.next.keyAt = 0;
        step.next.keyUp = false;
        step.next.upAfter.clear();
        // The Up after a decline: one only, whatever this look finds.
        if (state.keyUp) {
            if (moved)
                return step;
            return act(ClaudeTrustStep::Decline, QStringLiteral("up_not_verified after=") + state.upAfter);
        }

        QString why;
        if (!sameBox)
            why = QStringLiteral("box_changed_after_down");
        else if (typedSince)
            why = QStringLiteral("person_typed_after_down");
        else if (!moved)
            why = QStringLiteral("pointer_not_moved_by_down");
        else if (now - state.keyAt > kClaudeTrustStepMs)
            why = QStringLiteral("look_too_late_after_down");
        else if (!look.cursorAtBox)
            why = QStringLiteral("cursor_not_at_prompt_after_down");
        if (why.isEmpty())
            return act(ClaudeTrustStep::Return);
        // The pointer left on the yes by the Down, no key of the person's since:
        // put it back on "No, exit", where Claude Code opened the box, so the
        // box left to the person is the one it drew.
        if (moved && !typedSince) {
            step.next.keyAt = now;
            step.next.keyUp = true;
            step.next.upAfter = why;
            return act(ClaudeTrustStep::Up, why);
        }
        return act(ClaudeTrustStep::Decline, why);
    }

    // Once per box: the one answered, or left to the person, stays so until a
    // look finds no trust question on screen.
    if (box.matched && box.hash == state.hash)
        return step;
    // Claude Code in this tab, not at the far end of a remote login; look again
    // while the foreground is not yet known (kAutoAnswerFgRetries). Said in the
    // log for a whole box only: Claude Code leaves its last frame on screen when
    // it exits, and a shell under that frame is no question.
    if (!look.claudeInTab) {
        if (state.fgRetries < kAutoAnswerFgRetries) {
            step.next.fgRetries = state.fgRetries + 1;
            return wait(kAutoAnswerFgRetryMs);
        }
        if (box.matched)
            return act(ClaudeTrustStep::Decline, QStringLiteral("foreground_not_claude"));
        return step;
    }
    // Shown, but not as drawn for a folder that sets up nothing of its own, or
    // not all of it yet: the person's.
    if (!box.matched)
        return act(ClaudeTrustStep::Decline, QStringLiteral("trust_box_not_matched failed=") + box.failReason);
    // The box waiting for input, as a permission box must be: the cursor on it,
    // or below it past blank rows only.
    if (!look.cursorAtBox)
        return act(ClaudeTrustStep::Decline, QStringLiteral("cursor_not_at_prompt"));
    // The person typing here -- the Return that started Claude Code counts too:
    // look again once they have stopped.
    if (look.typedAt != 0 && now - look.typedAt < kClaudeTrustTypingMs)
        return wait(kClaudeTrustTypingMs - (now - look.typedAt));

    step.next.hash = box.hash;
    // The pointer opens on "No, exit". On the yes already, someone moved it --
    // the person, or a paired device, whose keys this app does not see -- and
    // the answer is theirs.
    if (box.onYes)
        return act(ClaudeTrustStep::Decline, QStringLiteral("pointer_not_on_no"));
    step.next.keyAt = now;
    step.next.keyUp = false;
    return act(ClaudeTrustStep::Down);
}

QString claudeTrustKey(bool up, bool appCursorKeys)
{
    QString key = appCursorKeys ? QStringLiteral("\x1bO") : QStringLiteral("\x1b[");
    key += up ? QLatin1Char('A') : QLatin1Char('B');
    return key;
}

} // namespace Konsole
