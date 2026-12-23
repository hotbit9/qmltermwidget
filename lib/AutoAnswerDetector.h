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

// App-side auto-answer permission-prompt detector.
//
// NOT log-only: a match here leads to a real keystroke. KSession::runAutoAnswerScan
// feeds this detector, and on a match -- past the per-session phrase gate and
// the one-shot latch -- sends Enter via sendTextSynthetic(). The session DAEMON's
// separate recognizer is the log-only one; it only reports what it would answer
// and never injects. Do not conflate the two.
//
// This is the APP-SIDE recognizer: it operates on the terminal EMULATOR's
// already-rendered visible grid (one clean text row per line, wrapping and
// absolute-column cursor moves already resolved) rather than the raw PTY byte
// stream.
//
// In a tab running Claude Code a box is answered when one of the known
// questions is on screen and the U+276F pointer rests on option 1 under it,
// reading exactly that question's once-only approval ("Yes"; "Yes, run it" for
// a dynamic workflow) -- never a "don't ask again"/"allow all" grant. That is
// all: the number of options, the key hints and the box's place on the screen
// are not looked at. KSession answers it with Enter, which takes the pointed
// option, when the cursor is at it and it has been up for kAutoAnswerFirstMs:
// once each time it appears, and again while it still waits
// (kAutoAnswerRecheckFirstMs). In a remote login, where no AI is known to run,
// the key hints have to be drawn as well, and KSession checks where the box is.
//
// The detector is PURE (no view dependency): it takes a visible-screen snapshot
// and returns a match. The scan scheduling/latch/enabled-gate and the log
// live in the driver (KSession).
//
// That match is Claude Code's alone. The other AI command-line programs
// (Codex, Gemini CLI, Copilot CLI, Antigravity CLI) are answered by the second
// path below, matchAutoAnswerPrompt: the question is found with find_prompt and
// question_contains from shared/prompt_block.cpp, the same code the daemon
// answers listed questions with, and the answer is Enter on the option the
// pointer already rests on, which has to be option 1, reading the phrase's own
// answer.
//
// A third path answers one question only, Claude Code's folder trust, whose
// answer is not option 1: detectClaudeTrustPrompt and claudeTrustStep, for
// KSession::runClaudeTrustScan, under a switch of its own.

#ifndef CRT_AUTOANSWER_DETECTOR_H
#define CRT_AUTOANSWER_DETECTOR_H

#include <QSet>
#include <QString>
#include <QVector>

namespace Konsole
{

/// One user-facing trigger PHRASE: the question, as people read it on screen,
/// that the user enables or disables.
struct AutoAnswerPhrase {
    QString id;              // stable key; survives editing `text`. Its prefix names the AI: see AutoAnswerAi.
    QString text;            // the question prefix shown in settings
    bool    defaultEnabled = true;
    /// Whether the question may sit one paragraph above the options, with a
    /// paragraph of the program's own between (Codex sets a tool's arguments
    /// there, Gemini CLI and Antigravity CLI an explanation). Read by the
    /// prompt path only; Claude Code's boxes are matched row by row.
    bool    setApart = false;
};

/// The AI command-line programs CRT Plus answers for, in the order Settings
/// lists them. The same table as app/qml/AiCatalog.js: a phrase's or a rule's
/// id starts with the AI's prefix ("codex.tool", "claude.user.1700000000"),
/// the tab's foreground process names the AI, and MSG_TAB_RULES carries it in
/// the flags byte as `wire` (TAB_AI_* in shared/local_protocol.h). An id with no known
/// prefix belongs to no AI in particular.
struct AutoAnswerAi {
    const char *prefix;
    const char *process;     // "agy" is Antigravity CLI
    quint8      wire;
    const char *name;        // what people call it, for the audit log
    bool        claude;      // matched by detectAutoAnswerPrompt, not by matchAutoAnswerPrompt
};

/// The AI whose prefix starts `id`, or nullptr.
const AutoAnswerAi *autoAnswerAiOfId(const QString &id);

/// The AI whose foreground program is `program` (as Session::foregroundProgram
/// names it), or nullptr for any other program.
const AutoAnswerAi *autoAnswerAiOfProgram(const QString &program);

/// The built-in phrases, in display order: Claude Code's from the variant table,
/// then the other programs', whose wording was read off their screens. Seeds the
/// Mac settings list and, via it, each new session's enabled set. Only Claude
/// Code's are enabled as shipped.
QVector<AutoAnswerPhrase> autoAnswerDefaultPhrases();

/// Replace the live phrase list with the user's edited one. Claude Code's
/// phrases -- and those with no known prefix -- become detectAutoAnswerPrompt's
/// variants: built-in ones keep their option-1 label and key-hint flag; unknown
/// ones are answered on a bare "Yes", with key hints needed in a remote login.
/// Every phrase is kept for autoAnswerPhrasesOf.
/// Ignores blank prefixes. It refuses to leave Claude Code's detector empty;
/// the other programs' phrases are taken as given, an empty list included.
void setAutoAnswerPhrases(const QVector<AutoAnswerPhrase> &phrases);

/// The live phrases the prompt path matches in a tab running `ai`: those whose
/// id carries its prefix, and those with no known prefix, in list order.
QVector<AutoAnswerPhrase> autoAnswerPhrasesOf(const AutoAnswerAi &ai);

/// Whether `program` (as Session::foregroundProgram names it) is a remote login
/// -- ssh and the others TAB_REMOTE_LOGIN_PROGRAMS in shared/ai_names.h lists --
/// whose far end may run any of the AI programs.
bool autoAnswerRemoteLogin(const QString &program);

/// The phrases the prompt path matches in a remote-login tab, where the AI on
/// the far end is not known: autoAnswerPhrasesOf every AI but Claude Code (whose
/// boxes detectAutoAnswerPrompt matches), each phrase once: the AIs in table
/// order, each one's phrases in list order.
QVector<AutoAnswerPhrase> autoAnswerRemotePhrases();

/// What the prompt path found on a screen. `screen` is the tab's text as a tool
/// reading it gets it (Emulation::readableText, rows joined by '\n'), which is
/// what the daemon matches too.
struct AutoAnswerPromptMatch {
    bool    prompt   = false;    // a question with options is on screen
    bool    matched  = false;    // an armed phrase is in its question and the pointer rests on option 1, its answer
    QString phraseId;            // the phrase that matched, first in list order
    QString unarmedPhraseId;     // when nothing matched: the first phrase in the question that this session has off
    QString answerNotFirstPhraseId;  // when nothing matched: the first armed phrase in the question whose answer is not option 1
    bool    pointerOnFirst = false;
    QString option;              // option 1's label as read, for the audit line
    QString signature;           // the question and the option lines as read: the one-shot latch key
    int     firstRow = -1;       // the screen rows of the prompt: its first option, and its last
    int     lastRow  = -1;       // option or wrapped label row, or the key hints under it
};

/// Match `phrases` against the question on `screen`. A phrase counts when it is
/// in `armed`, question_contains finds its text (with its own setApart) and,
/// for a built-in phrase, its answer as captured -- the once-only "Allow" or
/// "Yes" -- names option 1 (answer_names_option). The answer is then Enter,
/// which takes the pointed option, so a match is reported only with the
/// pointer on option 1 -- every program opens its prompts there. The pointer is
/// never moved and no digit is typed. A phrase the person wrote names no answer
/// and is taken on option 1 whatever it reads.
AutoAnswerPromptMatch matchAutoAnswerPrompt(const QString &screen,
                                            const QVector<AutoAnswerPhrase> &phrases,
                                            const QSet<QString> &armed);

/// Whether a prompt found on rows firstRow..lastRow of `rows` is the one waiting
/// for input: the cursor (`cursorRow`, a row of `rows`) is on those rows, or
/// below them with every row after lastRow down to its own blank. A prompt an AI
/// reproduces in its reply has the AI's input box under it, and one printed
/// earlier in a remote login the far end's shell line: an answer would go there.
/// Anywhere above them for a Claude Code box in a remote login
/// (`remoteClaudeBox`), whose far end may park the cursor there. An unknown
/// cursor (-1) is not at the prompt.
bool autoAnswerCursorAtPrompt(const QVector<QString> &rows, int firstRow, int lastRow,
                              int cursorRow, bool remoteClaudeBox);

/// Whether `row` is a row of key hints read as a remote login's prompts are: it
/// starts, past a box border and indent, with a key ("Esc to cancel", "enter
/// continue", "↑/↓ to navigate"). Words of a footer further along -- a shell
/// line `echo 'Esc to cancel'` -- do not make one.
bool autoAnswerKeyHintRow(const QString &row);

/// Whether a question with options is on `screen` (the same text as above),
/// for clearing the one-shot latches once an answered prompt has gone.
bool autoAnswerPromptOnScreen(const QString &screen);

// Result of a scan. `matched` false => no box to answer on the grid.
// questionRow / lastRow are visible-screen row indices (0 = top visible row);
// the driver checks the cursor's place with them, and in a remote login the
// box's. regionHash is a per-box latch key derived from the command-context rows
// ABOVE the question down through the option/footer rows, so a genuinely
// different box (a different command — even one that renders Bash's identical
// generic two-option text) gets a distinct hash and re-fires, while repaints of
// the SAME box stay identical.
struct AutoAnswerMatch {
    bool    matched     = false;
    QString variantId;              // e.g. "claude.edit"
    QString phraseId;               // grouping key; see AutoAnswerPhrase
    QString opt1Label;              // option 1's label: "Yes", or "Yes, run it"
    quint32 regionHash  = 0;
    int     questionRow = -1;
    int     lastRow     = -1;       // the key hints' row, or the last option row
    int     footerRow   = -1;       // the key hints' row, -1 when none is drawn under the options
    bool    mcpTool     = false;    // the box is for an MCP tool, its "(MCP)" row in view (claude_mcp_tool_box)
};

/// Whether Claude Code's boxes for MCP tools are answered: Settings > AI, on as
/// shipped. Process-global like the phrase list (setAutoAnswerPhrases); with it
/// off KSession leaves a box whose AutoAnswerMatch::mcpTool is set to the person.
void setAutoAnswerMcp(bool on);
bool autoAnswerMcp();

// Optional diagnostic capture of WHY a scan matched or failed.
// Populated only when a non-null pointer is passed to detectAutoAnswerPrompt().
// candidateRow/contextRows describe the box that determined the outcome (the
// matched box on success, else the bottom-most row bearing a known question
// prefix); failReason names the first predicate that rejected that candidate.
// Zero-cost when unused: every write is behind a null check, so passing no
// pointer (the shipping call path) populates nothing. scripts/test-appaa-detector.sh
// asserts on failReason, so this is test infrastructure, not debug scaffolding.
struct AutoAnswerDiag {
    QString          questionPrefix;       // family prefix found on the grid, or empty
    int              candidateRow    = -1; // grid row bearing that prefix
    QString          failReason;           // first failing predicate; empty on a match
    int              contextStartRow = -1; // absolute grid index of contextRows[0]
    QVector<QString> contextRows;          // raw grid rows around the candidate (rule..footer)
    // One entry per variant tried, as "<variantId>:<failReason>".
    // The single failReason above only ever holds the FIRST failure at the FIRST
    // prefix-bearing row, which hides the common case of several variants each
    // failing a different predicate on the same box.
    QStringList      attempts;
};

// Scan the emulator's visible-screen rows (each a full-width row, blanks as
// U+0020, box/pointer glyphs verbatim) for a Claude Code permission box to
// answer. Scans bottom-up so it locks onto the lowest (live) box if a stale one
// is still visible higher on the screen. With `remoteLogin` the box's key hints
// have to be drawn under its options too (not for WebFetch's box, which has
// none). Side-effect free.
AutoAnswerMatch detectAutoAnswerPrompt(const QVector<QString> &rows,
                                       AutoAnswerDiag *diag = nullptr,
                                       bool remoteLogin = false);

// Whether `rows` holds a screen and none of its rows starts with a question
// detectAutoAnswerPrompt knows: the box last answered has left the screen, if
// only for one redraw. Claude Code takes the answer and can draw the next box tens
// of milliseconds later, and when the same tool asks again (two background
// agents or two parallel calls of one MCP tool) that box's rows can be the
// answered one's cell for cell. A scan comes with the emulator's screen
// updates, which gather 10 to 40 ms of output each, and the screen between the
// two boxes can last 15 ms, so no scan may see it. KSession looks at every
// block of output for this while an answer to Claude Code in the tab holds its
// one-shot latch, and lets the latch go. Side-effect free.
bool autoAnswerQuestionGone(const QVector<QString> &rows);

/// How long a tab's output has to be still before KSession looks for Claude
/// Code's folder-trust question (runClaudeTrustScan), and after a key it sent
/// there: a box is drawn in a burst, then the screen is quiet (the session
/// daemon waits the same). Permission prompts are looked for at once.
constexpr int kAutoAnswerSettleMs = 400;
/// How long a Claude Code box has to be on screen, the cursor at it, before its
/// first answer. One just drawn may not take keys yet: what is sent then goes to
/// the input box, where Enter would send what the person has written there.
constexpr int kAutoAnswerFirstMs = 300;
/// A session the daemon keeps learns its foreground program up to two seconds
/// late, and a question can come as its program starts: while the foreground is
/// not yet known to be an AI, a look is taken again this many times, this far
/// apart, unless output starts a fresh one first.
constexpr int kAutoAnswerFgRetries = 3;
constexpr int kAutoAnswerFgRetryMs = 1000;

/// An answer can be lost all the same: twice Claude Code took no "1" sent at
/// once, 17 ms after its box matched, and each box then waited on a quiet
/// screen, latched, with no second try, for over half a minute (measured on the
/// MacBook Pro, 2026-12-15). So after every answer KSession
/// looks at the screen again, kAutoAnswerRecheckFirstMs after the first answer
/// to a prompt and kAutoAnswerRecheckMs after each later one, and while the
/// prompt answered is still there, the same, and waiting, it answers it again.
/// The looks end when it leaves the screen or another takes its place.
///
/// Still there is not yet waiting: an AI's reply that quotes a prompt reads the
/// same and stays, and every answer goes to the input box under it. Claude Code
/// has the cursor on option 1 while its box waits (in every recording of one,
/// core/autoanswer_fixtures, and as read off live tabs), so its box is answered
/// only with the cursor at it (autoAnswerCursorAtPrompt), and then there is no
/// last try: a box is never left waiting.
constexpr int kAutoAnswerRecheckFirstMs = 1000;
constexpr int kAutoAnswerRecheckMs = 5000;
/// The other programs' cursor says nothing as sure: Antigravity CLI leaves it
/// on its status line, under the prompt and out of it. Their prompts get this
/// many answers at most, the first one included -- except in a remote login,
/// where each answer needs the cursor at the prompt anyway.
constexpr int kAutoAnswerPromptTries = 3;

/// How long after the `answersSent`-th answer to one prompt KSession looks
/// at the screen again.
inline int autoAnswerRecheckDelayMs(int answersSent)
{
    return answersSent <= 1 ? kAutoAnswerRecheckFirstMs : kAutoAnswerRecheckMs;
}

/// Whether Claude Code's folder-trust question is answered "Yes, I trust this
/// folder" in every tab, those the person opened included, whether or not
/// auto-approve is on: Settings > AI, off as shipped. Process-global like the
/// MCP switch; switching it on has every session look at its screen once, for a
/// question already waiting. Defined in ksession.cpp, beside the sessions it
/// looks in (KSession::runClaudeTrustScan).
void setAutoAnswerClaudeTrust(bool on);

/// Claude Code's folder-trust question, as read off the visible grid. Its two
/// options carry no numbers, the pointer opens on "No, exit", and the dialog
/// takes no printable key (2.1.332's TrustDialog: hideIndexes, focus "cancel",
/// disablePrintableKeybindings), so the answer is a Down and then, once a later
/// look shows the pointer moved to "Yes, I trust this folder", Return.
struct ClaudeTrustMatch {
    bool    shown       = false;  // a row starts with the question
    bool    matched     = false;  // the whole box, drawn for a folder that sets up nothing of its own
    bool    onYes       = false;  // matched: the pointer is on "Yes, I trust this folder", not on "No, exit"
    int     questionRow = -1;
    int     lastRow     = -1;     // matched: the footer's row
    quint32 hash        = 0;      // matched: the box's ink without its pointer, the same whichever option it points at and however wide it is drawn
    QString failReason;           // shown, not matched: the first part not as Claude Code draws it
};

/// Look for the trust question on the emulator's visible rows (as
/// detectAutoAnswerPrompt takes them). A match needs every part of the box as
/// Claude Code 2.1.318, 2.1.332 and 2.1.348 draw it: the "Accessing
/// workspace:" title above the question; between the question and the options
/// nothing but the question, "Claude Code'll be able to read, edit, and execute
/// files here.", the home folder's added sentence or not, "Files here can run
/// code and change settings without asking." or not, and "Security guide", with
/// its address (https://code.claude.com/docs/en/security) or without -- so a box that lists hooks, MCP servers, approved tools or
/// other settings of the folder's own does not match; exactly "No, exit" then
/// "Yes, I trust this folder", in one column, the pointer on one of them; and
/// the key hints under them as the last row with ink on screen. The bottom-most
/// question is the one read. Side-effect free.
ClaudeTrustMatch detectClaudeTrustPrompt(const QVector<QString> &rows);

/// The person's keys in a tab leave its trust question to them this long: the
/// same quiet the session daemon keeps after the person's last key before it
/// types into a tab.
constexpr qint64 kClaudeTrustTypingMs = 3000;
/// The look that checks a Down (or an Up) comes kAutoAnswerSettleMs after the
/// redraw the key causes. One later than this is not about the screen the key
/// was sent to.
constexpr qint64 kClaudeTrustStepMs = 2000;

/// What KSession keeps between looks at one tab's trust question. Times are ms
/// on a monotonic clock, never 0, which stands for none.
struct ClaudeTrustState {
    quint32 hash      = 0;      // the box answered or left to the person (ClaudeTrustMatch::hash): not acted on again until a look finds no trust question on screen. 0 for none
    qint64  keyAt     = 0;      // when the Down -- or the Up after a decline -- went to the box `hash`; 0 while no key waits for the look after it
    bool    keyUp     = false;  // keyAt: that key was the Up
    QString upAfter;            // keyUp: the decline the Up was sent after
    int     fgRetries = 0;      // looks taken again while the foreground was not yet known to be Claude Code; reset by output
};

/// One look at a tab's screen, as claudeTrustStep takes it.
struct ClaudeTrustLook {
    ClaudeTrustMatch box;               // detectClaudeTrustPrompt of the visible rows
    bool             cursorAtBox = false;  // box.matched: autoAnswerCursorAtPrompt over its rows (not in a remote login)
    bool             claudeInTab = false;  // the foreground program is Claude Code, in this tab
    qint64           now         = 0;      // the time of the look
    qint64           typedAt     = 0;      // the person's last key in this tab on this Mac; 0 for none
};

/// What to do after a look. KSession carries it out and keeps `next`.
struct ClaudeTrustStep {
    enum Action {
        None,     // nothing
        Wait,     // look again `waitMs` from now
        Down,     // send a Down: the pointer opens on "No, exit"
        Up,       // send an Up, putting back the pointer the Down moved, and log `reason` as a decline
        Return,   // send Return: the pointer was seen moved onto "Yes, I trust this folder"
        Decline,  // log `reason`; the box is the person's
    };
    Action           action = None;
    qint64           waitMs = 0;
    QString          reason;
    ClaudeTrustState next;
};

/// The trust answer's every decision, from the state kept and one look, so that
/// it can be tested apart from a terminal. A box is answered once (the latch,
/// `hash`, let go when a look finds no trust question): with Claude Code in the
/// tab, the cursor at the box, the pointer on "No, exit" and no key of the
/// person's for kClaudeTrustTypingMs, a Down; then Return once a look within
/// kClaudeTrustStepMs of it shows the same box with the pointer on the yes and
/// no key of the person's since. A look in that time that finds the pointer not
/// moved yet looks again once the time is up. Any other end leaves the box to
/// the person; one with the pointer on the yes and no key of the person's since
/// the Down gets one Up, and the look after it checks the pointer went back.
/// Side-effect free.
ClaudeTrustStep claudeTrustStep(const ClaudeTrustState &state, const ClaudeTrustLook &look);

/// The bytes a Down (or, `up`, an Up) key sends, as the keyboard translator
/// sends them for the cursor-key mode the program set (DECCKM): "ESC O B" in
/// application mode, "ESC [ B" in normal mode.
QString claudeTrustKey(bool up, bool appCursorKeys);

} // namespace Konsole

#endif // CRT_AUTOANSWER_DETECTOR_H
