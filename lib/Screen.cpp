/*
   This file is part of Konsole, an X terminal.

   Copyright 2007-2008 by Robert Knight <robert.knight@gmail.com>
   Copyright 1997,1998 by Lars Doelle <lars.doelle@on-line.de>

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; either version 2 of the License, or
   (at your option) any later version.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA
   02110-1301  USA.
   */

// Own
#include "Screen.h"

// Standard
#include <cstdio>
#include <cstdlib>
#include <unistd.h>
#include <cstring>
#include <cctype>
#include <deque>

// Qt
#include <QTextStream>
#include <QDate>
#include <QHash>

// KDE
//#include <kdebug.h>

// Konsole
#include "konsole_wcwidth.h"
#include "TerminalCharacterDecoder.h"

using namespace Konsole;

//Macro to convert x,y position on screen to position within an image.
//
//Originally the image was stored as one large contiguous block of
//memory, so a position within the image could be represented as an
//offset from the beginning of the block.  For efficiency reasons this
//is no longer the case.
//Many internal parts of this class still use this representation for parameters and so on,
//notably moveImage() and clearImage().
//This macro converts from an X,Y position into an image offset.
#ifndef loc
#define loc(X,Y) ((Y)*columns+(X))
#endif


Character Screen::defaultChar = Character(' ',
        CharacterColor(COLOR_SPACE_DEFAULT,DEFAULT_FORE_COLOR),
        CharacterColor(COLOR_SPACE_DEFAULT,DEFAULT_BACK_COLOR),
        DEFAULT_RENDITION);

//#define REVERSE_WRAPPED_LINES  // for wrapped line debug

// ---------------------------------------------------------------------------
// HistoryRepaintFilter
//
// Some programs drawing in the main screen (AI command-line tools among them)
// repaint all of their output after erasing only the visible rows. When that
// output is taller than the window, its rows above the window are already in
// history, and the repaint scrolls them in a second time, right after the
// first copy (measured: a 410-line block twice, back to back).
//
// The filter sees each line on its way into history and leaves out a run
// that repeats the newest lines of history line for line:
//   - It keeps a hash of each of the last kWindow lines that went into
//     history and, for lines with a letter or digit ("content" lines), where
//     each hash was. Nothing scans history itself.
//   - A run begins only at a content line, matched to an earlier copy of it,
//     and takes in the blank or border lines held just before it when they
//     repeat the lines before that copy. Lines are held, not yet in history,
//     while a run is followed.
//   - A run is left out only when it reaches the newest line of history (the
//     repeat sits right after its first copy), is at least kMinLines long
//     with kMinContent content lines that are not all the same, holds every
//     content line held so far, and is not one short block said over and
//     over. The lines after it are then taken afresh.
//   - Every other line goes into history unchanged and in order: a run that
//     breaks off, or never reaches the newest line, gives back all it held.
//     The owner commits held lines after a short while without a decision.
// ---------------------------------------------------------------------------
namespace Konsole
{

class HistoryRepaintFilter
{
public:
    struct Line
    {
        QVector<Character> cells;
        quint64 hash = 0;
        bool wrapped = false;
        bool content = false;
    };

    // Newest history lines a repeat is compared with: a few thousand, as a
    // measured repaint repeated 410 lines and an output can be many windows tall.
    static constexpr int kWindow = 4096;
    static constexpr int kMinLines = 4;
    static constexpr int kMinContent = 2;
    // Blank or border lines held ahead of a line that may begin a run.
    static constexpr int kLeadIn = 32;
    // Earlier copies of one line tried (newest first), and runs followed at once.
    static constexpr int kMaxCandidates = 32;
    static constexpr int kMaxRuns = 64;

    // A line that went into history without being offered.
    void record(const Character* cells, int count, bool wrapped)
    {
        quint64 hash = 0;
        bool content = false;
        key(cells, count, wrapped, hash, content);
        remember(hash, content);
    }

    // A line on its way into history. Appends to `commit`, in order, the
    // lines that go into history now; this line may be among them, be held,
    // or be left out with the run it completes.
    void offer(const QVector<Character>& cells, bool wrapped, QVector<Line>& commit);

    // Every held line, in order, for history.
    void takeHeld(QVector<Line>& commit)
    {
        _runs.clear();
        commitHeld(_held.size(), commit);
    }

    // Forget everything, held lines included.
    void clear()
    {
        _ring.clear();
        _next = 0;
        _where.clear();
        _held.clear();
        _runs.clear();
        _firstContent = -1;
        ++_generation;
    }

    bool hasHeld() const { return !_held.isEmpty(); }
    quint64 generation() const { return _generation; }

private:
    struct Entry
    {
        quint64 hash = 0;
        bool content = false;
    };
    struct Run
    {
        int start;              // index in _held of its first line
        qint64 source;          // number of the history line _held[start] repeats
        int content;            // its content lines
        quint64 someContent;    // the hash of one of them
        bool distinct;          // whether another one differs from that
    };

    static void key(const Character* cells, int count, bool wrapped,
                    quint64& hash, bool& content);
    static void addContent(Run& run, const Line& line);
    qint64 oldest() const { return qMax<qint64>(0, _next - kWindow); }
    const Entry& at(qint64 number) const { return _ring[int(number % kWindow)]; }
    void remember(quint64 hash, bool content);
    void commitHeld(int count, QVector<Line>& commit);
    void settle(int end, QVector<Line>& commit);
    bool startRuns(int i, QVector<Line>& commit);
    bool accepted(const Run& run, int end) const;
    void dropFrom(int start, QVector<Line>& commit);

    QVector<Entry> _ring;   // kWindow entries once anything is remembered
    qint64 _next = 0;       // number the next remembered line gets
    // Hash of a content line -> numbers of the lines in the window with it, oldest first.
    QHash<quint64, std::deque<qint64>> _where;
    QVector<Line> _held;
    QVector<Run> _runs;     // runs being followed; nothing is committed meanwhile
    int _firstContent = -1; // index in _held of the first content line, -1 for none
    quint64 _generation = 0;
};

void HistoryRepaintFilter::key(const Character* cells, int count, bool wrapped,
                               quint64& hash, bool& content)
{
    // Trailing blanks do not count: the same text can end in more or fewer.
    int end = count;
    while (end > 0) {
        const Character& c = cells[end - 1];
        if ((c.rendition & RE_EXTENDED_CHAR) || (c.character != ' ' && c.character != 0))
            break;
        --end;
    }
    quint64 h = wrapped ? 0x84222325cbf29ce4ULL : 0xcbf29ce484222325ULL;
    bool text = false;
    for (int k = 0; k < end; ++k) {
        const Character& c = cells[k];
        const bool extended = c.rendition & RE_EXTENDED_CHAR;
        const quint32 ch = quint32(c.character);
        h ^= quint64(ch) | (extended ? (quint64(1) << 32) : 0);
        h *= 0x9E3779B97F4A7C15ULL;
        h ^= h >> 29;
        // A letter or digit; never a space, punctuation or box drawing.
        if (!text && !extended)
            text = QChar::isLetterOrNumber(char32_t(ch));
    }
    h ^= quint64(end);
    h *= 0x9E3779B97F4A7C15ULL;
    hash = h ^ (h >> 31);
    content = text;
}

void HistoryRepaintFilter::addContent(Run& run, const Line& line)
{
    if (!line.content)
        return;
    if (run.content == 0)
        run.someContent = line.hash;
    else if (line.hash != run.someContent)
        run.distinct = true;
    ++run.content;
}

void HistoryRepaintFilter::remember(quint64 hash, bool content)
{
    if (_ring.isEmpty())
        _ring.resize(kWindow);
    Entry& slot = _ring[int(_next % kWindow)];
    if (_next >= kWindow && slot.content) {
        // The line leaving the window is the oldest one with its hash.
        const qint64 leaving = _next - kWindow;
        auto it = _where.find(slot.hash);
        if (it != _where.end()) {
            while (!it->empty() && it->front() <= leaving)
                it->pop_front();
            if (it->empty())
                _where.erase(it);
        }
    }
    slot.hash = hash;
    slot.content = content;
    if (content)
        _where[hash].push_back(_next);
    ++_next;
}

void HistoryRepaintFilter::commitHeld(int count, QVector<Line>& commit)
{
    if (count <= 0)
        return;
    for (int k = 0; k < count; ++k) {
        remember(_held[k].hash, _held[k].content);
        commit.append(std::move(_held[k]));
    }
    _held.remove(0, count);
    _firstContent = -1;
    for (int k = 0; k < _held.size(); ++k) {
        if (_held[k].content) {
            _firstContent = k;
            break;
        }
    }
    ++_generation;
}

// Commit what is held before `end`, except the blank or border lines right
// before it (at most kLeadIn), which may still lead a run.
void HistoryRepaintFilter::settle(int end, QVector<Line>& commit)
{
    int keep = end;
    while (keep > 0 && !_held[keep - 1].content && end - keep < kLeadIn)
        --keep;
    commitHeld(keep, commit);
}

void HistoryRepaintFilter::dropFrom(int start, QVector<Line>& commit)
{
    _runs.clear();
    commitHeld(start, commit);  // blank or border lines that did not repeat
    _held.clear();
    _firstContent = -1;
    ++_generation;
}

bool HistoryRepaintFilter::accepted(const Run& run, int end) const
{
    const int n = end - run.start;
    if (n < kMinLines || run.content < kMinContent || !run.distinct)
        return false;
    // One short block said over and over (a line printed many times) repeats
    // itself, not an earlier copy: refuse a run whose smallest period is at
    // most half its length.
    QVarLengthArray<int, 512> border(n);
    border[0] = 0;
    for (int q = 1; q < n; ++q) {
        const quint64 h = _held[run.start + q].hash;
        int k = border[q - 1];
        while (k > 0 && h != _held[run.start + k].hash)
            k = border[k - 1];
        if (h == _held[run.start + k].hash)
            ++k;
        border[q] = k;
    }
    return 2 * (n - border[n - 1]) > n;
}

bool HistoryRepaintFilter::startRuns(int i, QVector<Line>& commit)
{
    const auto found = _where.constFind(_held[i].hash);
    if (found == _where.constEnd())
        return false;
    const std::deque<qint64>& seen = *found;
    int tried = 0;
    for (auto it = seen.rbegin(); it != seen.rend() && tried < kMaxCandidates; ++it, ++tried) {
        const qint64 copy = *it;
        if (copy < oldest())
            break;
        const qint64 diagonal = copy - i;
        bool followed = false;
        for (const Run& run : std::as_const(_runs)) {
            if (run.source - run.start == diagonal) {
                followed = true;
                break;
            }
        }
        if (followed)
            continue;
        Run run{i, copy, 0, 0, false};
        addContent(run, _held[i]);
        while (run.start > 0 && run.source > oldest()
               && at(run.source - 1).hash == _held[run.start - 1].hash) {
            --run.start;
            --run.source;
            addContent(run, _held[run.start]);
        }
        if (run.start > _firstContent)
            continue;   // a held content line before it is not part of it
        if (copy + 1 == _next) {
            // Already at the newest line of history: decided now.
            if (accepted(run, i + 1)) {
                dropFrom(run.start, commit);
                return true;
            }
            continue;
        }
        if (_runs.size() >= kMaxRuns)
            break;
        _runs.append(run);
    }
    return false;
}

void HistoryRepaintFilter::offer(const QVector<Character>& cells, bool wrapped,
                                 QVector<Line>& commit)
{
    const bool wasHolding = !_held.isEmpty();
    Line line;
    line.cells = cells;
    line.wrapped = wrapped;
    key(cells.constData(), cells.size(), wrapped, line.hash, line.content);
    _held.append(std::move(line));
    int i = _held.size() - 1;
    if (_firstContent < 0 && _held[i].content)
        _firstContent = i;

    if (!_runs.isEmpty()) {
        const Line& l = _held[i];
        int kept = 0;
        for (int r = 0; r < _runs.size(); ++r) {
            Run run = _runs[r];
            const qint64 number = run.source + (i - run.start);
            if (number >= _next || at(number).hash != l.hash)
                continue;   // broke off
            addContent(run, l);
            if (number + 1 == _next) {
                // Reached the newest line of history: nothing left to match.
                if (accepted(run, i + 1)) {
                    dropFrom(run.start, commit);
                    return;
                }
                continue;
            }
            _runs[kept++] = run;
        }
        _runs.resize(kept);
        if (_runs.isEmpty()) {
            // Every run broke off here: what they held goes into history.
            settle(i, commit);
            i = _held.size() - 1;
        }
    }

    if (_held[i].content && startRuns(i, commit))
        return;

    if (_runs.isEmpty())
        settle(_held.size(), commit);
    if (!wasHolding && !_held.isEmpty())
        ++_generation;
}

} // namespace Konsole

    Screen::Screen(int l, int c)
: lines(l),
    columns(c),
    screenLines(new ImageLine[lines+1] ),
    _scrolledLines(0),
    _droppedLines(0),
    history(new HistoryScrollNone()),
    cuX(0), cuY(0),
    currentRendition(0),
    _topMargin(0), _bottomMargin(0),
    selBegin(0), selTopLeft(0), selBottomRight(0),
    blockSelectionMode(false),
    effectiveForeground(CharacterColor()), effectiveBackground(CharacterColor()), effectiveRendition(0),
    lastPos(-1)
{
    lineProperties.resize(lines+1);
    for (int i=0;i<lines+1;i++)
        lineProperties[i]=LINE_DEFAULT;

    initTabStops();
    clearSelection();
    reset();
}

/*! Destructor
*/

Screen::~Screen()
{
    delete[] screenLines;
    delete history;
}

void Screen::cursorUp(int n)
    //=CUU
{
    if (n == 0) n = 1; // Default
    int stop = cuY < _topMargin ? 0 : _topMargin;
    cuX = qMin(columns-1,cuX); // nowrap!
    cuY = qMax(stop,cuY-n);
}

void Screen::cursorDown(int n)
    //=CUD
{
    if (n == 0) n = 1; // Default
    int stop = cuY > _bottomMargin ? lines-1 : _bottomMargin;
    cuX = qMin(columns-1,cuX); // nowrap!
    cuY = qMin(stop,cuY+n);
}

void Screen::cursorLeft(int n)
    //=CUB
{
    if (n == 0) n = 1; // Default
    cuX = qMin(columns-1,cuX); // nowrap!
    cuX = qMax(0,cuX-n);
}

void Screen::cursorNextLine(int n)
    //=CNL
{
    if (n == 0) {
        n = 1; // Default
    }
    cuX = 0;
    while (n > 0) {
        if (cuY < lines - 1) {
            cuY += 1;
        }
        n--;
    }

}

void Screen::cursorPreviousLine(int n)
    //=CPL
{
    if (n == 0) {
        n = 1; // Default
    }
    cuX = 0;
    while (n > 0) {
        if (cuY  > 0) {
            cuY -= 1;
        }
        n--;
    }
}

void Screen::cursorRight(int n)
    //=CUF
{
    if (n == 0) n = 1; // Default
    cuX = qMin(columns-1,cuX+n);
}

void Screen::setMargins(int top, int bot)
    //=STBM
{
    if (top == 0) top = 1;      // Default
    if (bot == 0) bot = lines;  // Default
    top = top - 1;              // Adjust to internal lineno
    bot = bot - 1;              // Adjust to internal lineno
    if ( !( 0 <= top && top < bot && bot < lines ) )
    { //Debug()<<" setRegion("<<top<<","<<bot<<") : bad range.";
        return;                   // Default error action: ignore
    }
    _topMargin = top;
    _bottomMargin = bot;
    cuX = 0;
    cuY = getMode(MODE_Origin) ? top : 0;

}

int Screen::topMargin() const
{
    return _topMargin;
}
int Screen::bottomMargin() const
{
    return _bottomMargin;
}

void Screen::index()
    //=IND
{
    if (cuY == _bottomMargin)
        scrollUp(1);
    else if (cuY < lines-1)
        cuY += 1;
}

void Screen::reverseIndex()
    //=RI
{
    if (cuY == _topMargin)
        scrollDown(_topMargin,1);
    else if (cuY > 0)
        cuY -= 1;
}

void Screen::nextLine()
    //=NEL
{
    toStartOfLine(); index();
}

void Screen::eraseChars(int n)
{
    if (n == 0) n = 1; // Default
    int p = qMax(0,qMin(cuX+n-1,columns-1));
    clearImage(loc(cuX,cuY),loc(p,cuY),' ');
}

void Screen::deleteChars(int n)
{
    Q_ASSERT( n >= 0 );

    // always delete at least one char
    if (n == 0)
        n = 1;

    // if cursor is beyond the end of the line there is nothing to do
    if ( cuX >= screenLines[cuY].count() )
        return;

    if ( cuX+n > screenLines[cuY].count() )
        n = screenLines[cuY].count() - cuX;

    Q_ASSERT( n >= 0 );
    Q_ASSERT( cuX+n <= screenLines[cuY].count() );

    screenLines[cuY].remove(cuX,n);
}

void Screen::insertChars(int n)
{
    if (n == 0) n = 1; // Default

    if ( screenLines[cuY].size() < cuX )
        screenLines[cuY].resize(cuX);

    screenLines[cuY].insert(cuX,n,' ');

    if ( screenLines[cuY].count() > columns )
        screenLines[cuY].resize(columns);
}

void Screen::repeatChars(int count)
    //=REP
{
    if (count == 0)
    {
        count = 1;
    }
    /**
     * From ECMA-48 version 5, section 8.3.103
     * If the character preceding REP is a control function or part of a
     * control function, the effect of REP is not defined by this Standard.
     *
     * So, a "normal" program should always use REP immediately after a visible
     * character (those other than escape sequences). So, lastDrawnChar can be
     * safely used.
     */
    for (int i = 0; i < count; i++)
    {
        displayCharacter(lastDrawnChar);
    }
}

void Screen::deleteLines(int n)
{
    if (n == 0) n = 1; // Default
    scrollUp(cuY,n);
}

void Screen::insertLines(int n)
{
    if (n == 0) n = 1; // Default
    scrollDown(cuY,n);
}

void Screen::setMode(int m)
{
    currentModes[m] = true;
    switch(m)
    {
        case MODE_Origin : cuX = 0; cuY = _topMargin; break; //FIXME: home
    }
}

void Screen::resetMode(int m)
{
    currentModes[m] = false;
    switch(m)
    {
        case MODE_Origin : cuX = 0; cuY = 0; break; //FIXME: home
    }
}

void Screen::saveMode(int m)
{
    savedModes[m] = currentModes[m];
}

void Screen::restoreMode(int m)
{
    currentModes[m] = savedModes[m];
}

bool Screen::getMode(int m) const
{
    return currentModes[m];
}

void Screen::saveCursor()
{
    savedState.cursorColumn = cuX;
    savedState.cursorLine  = cuY;
    savedState.rendition = currentRendition;
    savedState.foreground = currentForeground;
    savedState.background = currentBackground;
}

void Screen::restoreCursor()
{
    cuX     = qMin(savedState.cursorColumn,columns-1);
    cuY     = qMin(savedState.cursorLine,lines-1);
    currentRendition   = savedState.rendition;
    currentForeground   = savedState.foreground;
    currentBackground   = savedState.background;
    updateEffectiveRendition();
}

void Screen::resizeImage(int new_lines, int new_columns)
{
    if ((new_lines == lines) && (new_columns == columns))
        return;

    // Alternate screen or column-unchanged: no reflow, use legacy path
    if (_isAlternateScreen || new_columns == columns) {
        resizeImageLegacy(new_lines, new_columns);
        return;
    }

    // --- REFLOW PATH ---

    // Held lines belong to the history about to be reflowed, and what the
    // repaint filter remembers no longer matches history afterwards.
    if (_repaintFilter) {
        flushHeldHistory();
        _repaintFilterStale = true;
    }

    const int oldColumns = columns;
    const int oldLines = lines;
    const int histLineCount = history->getLines();
    const int totalPhysical = histLineCount + oldLines;

    // -------------------------------------------------------
    // Step 1: Collect all physical lines (history + screen)
    // -------------------------------------------------------
    QVector<QVector<Character>> allChars(totalPhysical);
    QVector<bool> allWrapped(totalPhysical);
    QVector<LineProperty> allFlags(totalPhysical, LINE_DEFAULT);

    // From history
    for (int i = 0; i < histLineCount; i++) {
        int len = history->getLineLen(i);
        allChars[i].resize(len);
        if (len > 0)
            history->getCells(i, 0, len, allChars[i].data());
        allWrapped[i] = history->isWrappedLine(i);
        // History doesn't store LINE_DOUBLEWIDTH/HEIGHT, so leave as DEFAULT
    }

    // From screen
    for (int i = 0; i < oldLines; i++) {
        allChars[histLineCount + i] = screenLines[i];
        allWrapped[histLineCount + i] = (lineProperties[i] & LINE_WRAPPED);
        allFlags[histLineCount + i] = lineProperties[i];
    }

    // -------------------------------------------------------
    // Step 2: Cursor position in physical line coordinates
    // -------------------------------------------------------
    int cursorPhysLine = histLineCount + cuY;
    int cursorPhysCol = cuX;

    // -------------------------------------------------------
    // Step 3: Build logical lines
    // -------------------------------------------------------
    struct PhysicalLine {
        QVector<Character> chars;
        bool wrapped;
        LineProperty extraFlags;
    };

    struct LogicalLine {
        QVector<Character> chars;
        bool hasDoubleWidthHeight;
        QVector<PhysicalLine> originalPhysicals;
    };

    QVector<LogicalLine> logicals;
    logicals.reserve(totalPhysical / 2 + 1);

    int cursorLogical = -1;
    int cursorLogicalCharOffset = -1;

    for (int i = 0; i < totalPhysical; i++) {
        // Determine if the PREVIOUS line was truly wrapped (not just
        // shell padding like zsh's PROMPT_SP which fills a line with
        // spaces causing LINE_WRAPPED to be set).
        //
        // Beyond the explicit LINE_WRAPPED flag set by the emulator, we also
        // apply a heuristic for TUI applications (Claude CLI, vim, htop, etc.)
        // that draw their UI via absolute cursor positioning. Such apps emit
        // \e[Y;1H to position the cursor, then write a row of content. The
        // emulator never marks these rows LINE_WRAPPED because the wrap
        // detection only fires when a glyph would be written PAST `columns`,
        // and TUI rows are sized to fit exactly. Without this heuristic,
        // TUI history is preserved verbatim at the old column width when the
        // user resizes the window — a wider window leaves dead space, a
        // narrower window clips. Two consecutive column-filling rows are
        // overwhelmingly TUI content rather than coincidental shell output,
        // so we treat them as a single logical line that the re-wrap loop
        // can flow into the new geometry.
        bool prevWrapped = false;
        if (i > 0 && allWrapped[i - 1]) {
            // Check if previous line was all default-char spaces
            const QVector<Character>& prevPhys = allChars[i - 1];
            bool allDefault = true;
            for (int c = 0; c < prevPhys.size(); c++) {
                if (!(prevPhys[c] == defaultChar)) {
                    allDefault = false;
                    break;
                }
            }
            prevWrapped = !allDefault;  // Only truly wrapped if it had real content
        } else if (i > 0 && !allWrapped[i - 1]) {
            // Heuristic: TUI content lacks LINE_WRAPPED markers because it
            // uses absolute cursor positioning. Detect by looking at both
            // sides of the boundary — both must fill (or nearly fill) the
            // old column width and end on a non-default cell. Requiring
            // BOTH sides be column-filling avoids merging a one-off
            // 80-char shell line ("$ printf '%80s' '' | tr ' ' x") into
            // the prompt that follows it.
            //
            // Reject the merge when either side touches a Unicode
            // box-drawing character (U+2500..U+257F) at the boundary —
            // those are unambiguous grid markers, not prose, and merging
            // them would coalesce TUI table rows (border + content) since
            // every box-drawing glyph counts as a "non-default cell".
            // We probe a few cells on each side (last K of prev / first
            // K of cur) so a content row that happens to start or end
            // mid-table column still gets recognised as a grid.
            const QVector<Character>& prevPhys = allChars[i - 1];
            const QVector<Character>& curPhys  = allChars[i];

            // Treat a row as "column-filling" if its visible width is at
            // least oldColumns - kFillSlack. Strict equality misses TUI
            // output that strips trailing whitespace before emitting the
            // row terminator.
            const int kFillSlack = 2;
            auto visibleLen = [&](const QVector<Character>& row) {
                int n = row.size();
                while (n > 0 && row[n - 1] == defaultChar) n--;
                return n;
            };
            const int prevLen = visibleLen(prevPhys);
            const int curLen  = visibleLen(curPhys);

            if (oldColumns > 0
                && prevLen >= oldColumns - kFillSlack
                && curLen  >= oldColumns - kFillSlack
                && prevLen > 0 && curLen > 0)
            {
                // Probe the boundary for box-drawing characters. K=4
                // cells on each side is enough to catch the typical
                // └─┴─┘ / ├─┤ run at a table seam without giving false
                // negatives on real prose that ends in punctuation.
                const int kProbe = 4;
                bool sawBoxDrawing = false;
                int probeFrom = qMax(0, prevLen - kProbe);
                for (int k = probeFrom; k < prevLen && !sawBoxDrawing; k++) {
                    if (prevPhys[k].isLineChar()) sawBoxDrawing = true;
                }
                int probeTo = qMin(curLen, kProbe);
                for (int k = 0; k < probeTo && !sawBoxDrawing; k++) {
                    if (curPhys[k].isLineChar()) sawBoxDrawing = true;
                }

                if (!sawBoxDrawing) {
                    const Character& prevLast = prevPhys[prevLen - 1];
                    const Character& curLast  = curPhys[curLen - 1];
                    if (!(prevLast == defaultChar) && !(curLast == defaultChar))
                        prevWrapped = true;
                }
            }
        }

        if (i == 0 || !prevWrapped) {
            // Start of a new logical line
            LogicalLine newLogical;
            newLogical.hasDoubleWidthHeight = false;
            logicals.append(newLogical);
        }

        LogicalLine& current = logicals.last();
        QVector<Character>& phys = allChars[i];
        LineProperty flags = allFlags[i];

        // Detect DOUBLEWIDTH/DOUBLEHEIGHT
        if (flags & (LINE_DOUBLEWIDTH | LINE_DOUBLEHEIGHT)) {
            current.hasDoubleWidthHeight = true;
        }

        // Determine effective length for this physical line
        int effectiveLen;
        if (allWrapped[i]) {
            // Check if this line is all default-char spaces (shell padding)
            bool allDefault = true;
            for (int c = 0; c < phys.size(); c++) {
                if (!(phys[c] == defaultChar)) {
                    allDefault = false;
                    break;
                }
            }
            if (allDefault) {
                // Shell padding line: treat as empty (strip all spaces)
                effectiveLen = 0;
            } else {
                // Real wrapped line: pad to full oldColumns width
                effectiveLen = oldColumns;
            }
        } else {
            // Final line of logical group: strip trailing defaultChar
            effectiveLen = phys.size();
            while (effectiveLen > 0 && phys[effectiveLen - 1] == defaultChar)
                effectiveLen--;
        }

        // Track cursor BEFORE appending (need current chars.size())
        if (i == cursorPhysLine) {
            cursorLogical = logicals.size() - 1;
            cursorLogicalCharOffset = current.chars.size() + cursorPhysCol;
        }

        // If this logical line has double-width/height, save original
        // physical lines for passthrough
        if (current.hasDoubleWidthHeight) {
            PhysicalLine orig;
            orig.chars = phys;
            orig.wrapped = allWrapped[i];
            orig.extraFlags = flags;
            current.originalPhysicals.append(orig);
        }

        // Append characters to logical line
        current.chars.reserve(current.chars.size() + effectiveLen);
        for (int c = 0; c < effectiveLen; c++) {
            current.chars.append(c < phys.size() ? phys[c] : defaultChar);
        }
    }

    // -------------------------------------------------------
    // Step 4: Re-wrap each logical line at new_columns
    // -------------------------------------------------------
    QVector<QVector<Character>> newPhysChars;
    QVector<bool> newPhysWrapped;
    QVector<LineProperty> newPhysFlags;
    int estimatedLines = totalPhysical + totalPhysical / 4;
    newPhysChars.reserve(estimatedLines);
    newPhysWrapped.reserve(estimatedLines);
    newPhysFlags.reserve(estimatedLines);

    int newCuY = 0, newCuX = 0;
    bool cursorFound = false;

    for (int li = 0; li < logicals.size(); li++) {
        const LogicalLine& logical = logicals[li];

        // --- DOUBLEWIDTH/DOUBLEHEIGHT: pass through without reflow ---
        if (logical.hasDoubleWidthHeight) {
            for (int p = 0; p < logical.originalPhysicals.size(); p++) {
                const PhysicalLine& orig = logical.originalPhysicals[p];
                newPhysChars.append(orig.chars);
                newPhysWrapped.append(orig.wrapped);
                newPhysFlags.append(orig.extraFlags);
            }
            // Cursor in a double-width line: preserve relative position
            if (li == cursorLogical && !cursorFound) {
                newCuY = newPhysChars.size() - 1;
                newCuX = qMin(cursorLogicalCharOffset, new_columns - 1);
                cursorFound = true;
            }
            continue;
        }

        const QVector<Character>& src = logical.chars;

        // Handle empty logical line (blank line from hard newline)
        if (src.isEmpty()) {
            if (li == cursorLogical && !cursorFound) {
                newCuY = newPhysChars.size();
                newCuX = 0;
                cursorFound = true;
            }
            newPhysChars.append(QVector<Character>());
            newPhysWrapped.append(false);
            newPhysFlags.append(LINE_DEFAULT);
            continue;
        }

        int logicalCharIdx = 0;

        while (logicalCharIdx < src.size()) {
            int physLineStartIdx = logicalCharIdx;
            QVector<Character> physLine;
            physLine.reserve(new_columns);
            int colsUsed = 0;

            while (logicalCharIdx < src.size()) {
                wchar_t ch = src[logicalCharIdx].character;

                // Padding character after double-width (character == 0)
                if (ch == 0) {
                    // Second cell of a double-width char -- already
                    // appended with the primary char below.
                    logicalCharIdx++;
                    continue;
                }

                int w = konsole_wcwidth(ch);
                if (w <= 0) w = 1;

                if (colsUsed + w > new_columns)
                    break;

                physLine.append(src[logicalCharIdx]);
                colsUsed += 1;

                // Double-width: also grab the padding cell
                if (w == 2) {
                    if (logicalCharIdx + 1 < src.size()
                        && src[logicalCharIdx + 1].character == 0) {
                        physLine.append(src[logicalCharIdx + 1]);
                        colsUsed += 1;
                        logicalCharIdx++;
                    } else {
                        // Synthesize padding cell
                        Character pad;
                        pad.character = 0;
                        pad.foregroundColor = src[logicalCharIdx].foregroundColor;
                        pad.backgroundColor = src[logicalCharIdx].backgroundColor;
                        pad.rendition = src[logicalCharIdx].rendition;
                        physLine.append(pad);
                        colsUsed += 1;
                    }
                }

                logicalCharIdx++;
            }

            bool isWrapped = (logicalCharIdx < src.size());

            // --- Cursor tracking ---
            if (li == cursorLogical && !cursorFound
                && cursorLogicalCharOffset >= physLineStartIdx
                && cursorLogicalCharOffset < logicalCharIdx)
            {
                newCuY = newPhysChars.size();
                // Compute column by walking from physLineStartIdx to offset
                newCuX = 0;
                for (int k = physLineStartIdx; k < cursorLogicalCharOffset; k++) {
                    if (k < src.size() && src[k].character == 0) continue;  // skip padding
                    if (k < src.size()) {
                        int kw = konsole_wcwidth(src[k].character);
                        if (kw <= 0) kw = 1;
                        newCuX += kw;
                    }
                }
                cursorFound = true;
            }

            newPhysChars.append(physLine);
            newPhysWrapped.append(isWrapped);
            newPhysFlags.append(LINE_DEFAULT);
        }

        // Cursor at end of logical line (past all chars)
        if (li == cursorLogical && !cursorFound) {
            newCuY = newPhysChars.size() - 1;
            // Column = width of the last physical line
            newCuX = 0;
            const QVector<Character>& lastPhys = newPhysChars.last();
            for (int k = 0; k < lastPhys.size(); k++) {
                if (lastPhys[k].character == 0) continue;
                int kw = konsole_wcwidth(lastPhys[k].character);
                if (kw <= 0) kw = 1;
                newCuX += kw;
            }
            cursorFound = true;
        }
    }

    // -------------------------------------------------------
    // Step 5: Split into history and screen
    // -------------------------------------------------------
    int totalNewPhys = newPhysChars.size();
    int newHistCount = qMax(0, totalNewPhys - new_lines);
    int newScrCount = qMin(totalNewPhys, new_lines);
    int scrStart = totalNewPhys - newScrCount;

    // Rebuild history
    QVector<QVector<Character>> histLines(newHistCount);
    QVector<bool> histWrapped(newHistCount);
    for (int i = 0; i < newHistCount; i++) {
        histLines[i] = newPhysChars[i];
        histWrapped[i] = newPhysWrapped[i];
    }

    int droppedByReflow = 0;
    if (newHistCount > 0 || history->getLines() > 0) {
        droppedByReflow = history->replaceAllLines(histLines, histWrapped);
        // Column reflow rewrote HistoryScroll non-append. Tell the
        // Mac-authoritative push pipeline (via Emulation observer) that
        // the next push must be a SNAPSHOT — every client-mirrored row index
        // is now invalidated.
        ++_histRebuiltCounter;
    }
    _droppedLines += droppedByReflow;

    // Rebuild screen
    delete[] screenLines;
    screenLines = new ImageLine[new_lines + 1];
    lineProperties.resize(new_lines + 1);

    for (int i = 0; i < newScrCount; i++) {
        screenLines[i] = newPhysChars[scrStart + i];
        lineProperties[i] = newPhysWrapped[scrStart + i]
                           ? (LINE_WRAPPED | newPhysFlags[scrStart + i])
                           : newPhysFlags[scrStart + i];
    }
    for (int i = newScrCount; i < new_lines + 1; i++) {
        screenLines[i] = ImageLine();
        lineProperties[i] = LINE_DEFAULT;
    }

    // -------------------------------------------------------
    // Step 6: Update dimensions, cursor, and bookkeeping
    // -------------------------------------------------------
    lines = new_lines;
    columns = new_columns;

    // Remap cursor from absolute physical line index to screen-relative
    cuX = qMin(newCuX, new_columns - 1);
    cuY = qMin(qMax(0, newCuY - newHistCount), new_lines - 1);

    // Preserve DECSTBM scroll-region margins across reflow when possible.
    //
    // Why this matters: TUI apps that pin a sticky UI to the bottom of the
    // terminal (Claude Code's prompt panel, less' status line, etc.) call
    // CSI N;Mr to carve out a scroll region with `bot < lines - 1`. If we
    // blindly reset margins to full-screen on resize, the pinned UI rows
    // end up INSIDE the new scroll region. The very next LF/wrap at the
    // last row routes through Screen::index() → scrollUp(1) → addHistLine(),
    // and the bottom-pinned UI row gets pushed into HistoryScroll.
    // Each subsequent redraw appends another phantom row — Mac's own view
    // still looks right because the TUI keeps overpainting the bottom, but
    // the Mac-authoritative DELTA_APPEND pushes ship duplicates to remote
    // clients that render HistoryScroll as a distinct scrollback view.
    //
    // Rules (in order). Note `lines` was reassigned to new_lines above, so
    // the "was the old margin full-screen?" check is keyed off `oldLines`
    // (captured before reflow) rather than `lines`:
    //   1. If the old margins were full-screen (top == 0 && bot == oldLines-1),
    //      treat that as "no custom DECSTBM" and grow to the new full-screen.
    //      Also covers the construction default (0, 0) reached via the
    //      Screen(l, c) ctor before any reset() runs.
    //   2. Otherwise, the program set a real DECSTBM region. Try to preserve
    //      it: clamp bottom to new_lines - 1, and if (0 <= top < clamped_bot)
    //      still holds, keep the (clamped) region.
    //   3. If even the clamped region is degenerate (top >= clamped_bot, or
    //      top out of new range), fall back to full-screen — better to drop
    //      the region than corrupt scrollback.
    const bool wasFullScreen = (_topMargin == 0
                                && _bottomMargin == oldLines - 1)
                            || (_topMargin == 0
                                && _bottomMargin == 0);
    if (wasFullScreen) {
        _topMargin    = 0;
        _bottomMargin = new_lines - 1;
    } else {
        const int clampedBottom = qMin(_bottomMargin, new_lines - 1);
        if (_topMargin >= 0
            && _topMargin < clampedBottom
            && clampedBottom < new_lines) {
            // Preserve (top, clampedBottom) — the DECSTBM region remains
            // expressible in the new geometry.
            _bottomMargin = clampedBottom;
        } else {
            _topMargin    = 0;
            _bottomMargin = new_lines - 1;
        }
    }
    initTabStops();
    clearSelection();

    // Reset stale drawing state
    lastPos = -1;
    lastDrawnChar = 0;

    // Reset saved cursor state (DECSC/DECRC). Programs that use this
    // are alternate-screen apps which skip the reflow path anyway.
    savedState.cursorColumn = 0;
    savedState.cursorLine = 0;

    // Set _scrolledLines for ScreenWindow viewport adjustment
    int newTotalLines = history->getLines() + new_lines;
    int oldTotalLines = histLineCount + oldLines;
    _scrolledLines = newTotalLines - oldTotalLines;
}

void Screen::resizeImageLegacy(int new_lines, int new_columns)
{
    if ((new_lines==lines) && (new_columns==columns)) return;

    // Capture DECSTBM scroll-region BEFORE any margin clobbering happens
    // inside this function. We restore (or clamp) at the end so TUI apps
    // that hold a sticky bottom panel via CSI N;Mr don't see their margins
    // wiped on resize — see the long comment in resizeImage() for the
    // phantom-scrollback-row failure mode this guards against.
    const int savedTopMargin    = _topMargin;
    const int savedBottomMargin = _bottomMargin;
    const int oldLines          = lines;

    const bool hasCustomScrollRegion = !(savedTopMargin == 0
                                         && (savedBottomMargin == oldLines - 1
                                             || savedBottomMargin == 0));

    if (cuY > new_lines-1)
    { // attempt to preserve focus and lines
        // Rows pushed out by the resize go straight into history, after any
        // held line; the repaint filter re-reads history before the next one.
        if (_repaintFilter) {
            flushHeldHistory();
            _repaintFilterStale = true;
        }
        _bottomMargin = lines-1; // Temporary, scoped to the scrollUp loop.
        for (int i = 0; i < cuY-(new_lines-1); i++)
        {
            // Row-only resizes happen during profile/font changes. For apps
            // with a DEC scroll region (Claude, vim-style TUIs), the visible
            // screen is application UI, not shell scrollback. Appending those
            // rows to HistoryScroll creates remote-only duplicate banners
            // because a remote client mirrors HistoryScroll separately from
            // the active screen. Preserve normal shell behavior for full-screen
            // margins.
            if (!_isAlternateScreen && !hasCustomScrollRegion && hasScroll())
                commitHistLine(screenLines[0], lineProperties[0] & LINE_WRAPPED);
            scrollUp(0,1);
        }
    }

    // create new screen lines and copy from old to new

    ImageLine* newScreenLines = new ImageLine[new_lines+1];
    for (int i=0; i < qMin(lines,new_lines+1) ;i++)
        newScreenLines[i]=screenLines[i];
    for (int i=lines;(i > 0) && (i<new_lines+1);i++)
        newScreenLines[i].resize( new_columns );

    lineProperties.resize(new_lines+1);
    for (int i=lines;(i > 0) && (i<new_lines+1);i++)
        lineProperties[i] = LINE_DEFAULT;

    clearSelection();

    delete[] screenLines;
    screenLines = newScreenLines;

    lines = new_lines;
    columns = new_columns;
    cuX = qMin(cuX,columns-1);
    cuY = qMin(cuY,lines-1);

    // Restore DECSTBM margins if still expressible under the new geometry.
    // Rules mirror resizeImage(): full-screen old margins grow to new
    // full-screen; a real DECSTBM region clamps its bottom and is preserved
    // when it remains non-degenerate; otherwise fall back to full-screen.
    const bool wasFullScreen = !hasCustomScrollRegion;
    if (wasFullScreen) {
        _topMargin    = 0;
        _bottomMargin = new_lines - 1;
    } else {
        const int clampedBottom = qMin(savedBottomMargin, new_lines - 1);
        if (savedTopMargin >= 0
            && savedTopMargin < clampedBottom
            && clampedBottom < new_lines) {
            _topMargin    = savedTopMargin;
            _bottomMargin = clampedBottom;
        } else {
            _topMargin    = 0;
            _bottomMargin = new_lines - 1;
        }
    }
    initTabStops();
    clearSelection();
}

void Screen::setDefaultMargins()
{
    _topMargin = 0;
    _bottomMargin = lines-1;
}


/*
   Clarifying rendition here and in the display.

   currently, the display's color table is
   0       1       2 .. 9    10 .. 17
   dft_fg, dft_bg, dim 0..7, intensive 0..7

   currentForeground, currentBackground contain values 0..8;
   - 0    = default color
   - 1..8 = ansi specified color

   re_fg, re_bg contain values 0..17
   due to the TerminalDisplay's color table

   rendition attributes are

   attr           widget screen
   -------------- ------ ------
   RE_UNDERLINE     XX     XX    affects foreground only
   RE_BLINK         XX     XX    affects foreground only
   RE_BOLD          XX     XX    affects foreground only
   RE_REVERSE       --     XX
   RE_TRANSPARENT   XX     --    affects background only
   RE_INTENSIVE     XX     --    affects foreground only

   Note that RE_BOLD is used in both widget
   and screen rendition. Since xterm/vt102
   is to poor to distinguish between bold
   (which is a font attribute) and intensive
   (which is a color attribute), we translate
   this and RE_BOLD in falls eventually apart
   into RE_BOLD and RE_INTENSIVE.
   */

void Screen::reverseRendition(Character& p) const
{
    CharacterColor f = p.foregroundColor;
    CharacterColor b = p.backgroundColor;

    p.foregroundColor = b;
    p.backgroundColor = f; //p->r &= ~RE_TRANSPARENT;
}

void Screen::updateEffectiveRendition()
{
    effectiveRendition = currentRendition;
    if (currentRendition & RE_REVERSE)
    {
        effectiveForeground = currentBackground;
        effectiveBackground = currentForeground;
    }
    else
    {
        effectiveForeground = currentForeground;
        effectiveBackground = currentBackground;
    }

    if (currentRendition & RE_BOLD)
        effectiveForeground.setIntensive();
}

void Screen::copyFromHistory(Character* dest, int startLine, int count) const
{
    Q_ASSERT( startLine >= 0 && count > 0 && startLine + count <= history->getLines() );

    for (int line = startLine; line < startLine + count; line++)
    {
        const int length = qMin(columns,history->getLineLen(line));
        const int destLineOffset  = (line-startLine)*columns;

        history->getCells(line,0,length,dest + destLineOffset);

        for (int column = length; column < columns; column++)
            dest[destLineOffset+column] = defaultChar;

        // invert selected text
        if (selBegin !=-1)
        {
            for (int column = 0; column < columns; column++)
            {
                if (isSelected(column,line))
                {
                    reverseRendition(dest[destLineOffset + column]);
                }
            }
        }
    }
}

void Screen::copyFromScreen(Character* dest , int startLine , int count) const
{
    Q_ASSERT( startLine >= 0 && count > 0 && startLine + count <= lines );

    for (int line = startLine; line < (startLine+count) ; line++)
    {
        int srcLineStartIndex  = line*columns;
        int destLineStartIndex = (line-startLine)*columns;

        for (int column = 0; column < columns; column++)
        {
            int srcIndex = srcLineStartIndex + column;
            int destIndex = destLineStartIndex + column;

            dest[destIndex] = screenLines[srcIndex/columns].value(srcIndex%columns,defaultChar);

            // invert selected text
            if (selBegin != -1 && isSelected(column,line + history->getLines()))
                reverseRendition(dest[destIndex]);
        }

    }
}

void Screen::getImage( Character* dest, int size, int startLine, int endLine ) const
{
    Q_ASSERT( startLine >= 0 );
    Q_ASSERT( endLine >= startLine && endLine < history->getLines() + lines );

    const int mergedLines = endLine - startLine + 1;

    Q_ASSERT( size >= mergedLines * columns );
    Q_UNUSED( size )

    const int linesInHistoryBuffer = qBound(0,history->getLines()-startLine,mergedLines);
    const int linesInScreenBuffer = mergedLines - linesInHistoryBuffer;

    // copy lines from history buffer
    if (linesInHistoryBuffer > 0)
        copyFromHistory(dest,startLine,linesInHistoryBuffer);

    // copy lines from screen buffer
    if (linesInScreenBuffer > 0)
        copyFromScreen(dest + linesInHistoryBuffer*columns,
                startLine + linesInHistoryBuffer - history->getLines(),
                linesInScreenBuffer);

    // invert display when in screen mode
    if (getMode(MODE_Screen))
    {
        for (int i = 0; i < mergedLines*columns; i++)
            reverseRendition(dest[i]); // for reverse display
    }

    // mark the character at the current cursor position
    int cursorIndex = loc(cuX, cuY + linesInHistoryBuffer);
    if(getMode(MODE_Cursor) && cursorIndex < columns*mergedLines)
        dest[cursorIndex].rendition |= RE_CURSOR;
}

void Screen::getLineStart( Character* dest , int count , int line ) const
{
    Q_ASSERT( line >= 0 && line < history->getLines() + lines );
    Q_ASSERT( count >= 0 );

    const int histLines = history->getLines();
    int length;
    if (line < histLines) {
        length = qMin(qMin(count, columns), history->getLineLen(line));
        if (length > 0)
            history->getCells(line, 0, length, dest);
    } else {
        const ImageLine &row = screenLines[line - histLines];
        length = qMin(qMin(count, columns), int(row.size()));
        for (int column = 0; column < length; ++column)
            dest[column] = row.at(column);
    }
    for (int column = qMax(0, length); column < count; ++column)
        dest[column] = defaultChar;
}

QVector<LineProperty> Screen::getLineProperties( int startLine , int endLine ) const
{
    Q_ASSERT( startLine >= 0 );
    Q_ASSERT( endLine >= startLine && endLine < history->getLines() + lines );

    const int mergedLines = endLine-startLine+1;
    const int linesInHistory = qBound(0,history->getLines()-startLine,mergedLines);
    const int linesInScreen = mergedLines - linesInHistory;

    QVector<LineProperty> result(mergedLines);
    int index = 0;

    // copy properties for lines in history
    for (int line = startLine; line < startLine + linesInHistory; line++)
    {
        //TODO Support for line properties other than wrapped lines
        if (history->isWrappedLine(line))
        {
            result[index] = (LineProperty)(result[index] | LINE_WRAPPED);
        }
        index++;
    }

    // copy properties for lines in screen buffer
    const int firstScreenLine = startLine + linesInHistory - history->getLines();
    for (int line = firstScreenLine; line < firstScreenLine+linesInScreen; line++)
    {
        result[index]=lineProperties[line];
        index++;
    }

    return result;
}

QVector<QPair<QVector<Character>, bool>> Screen::getHistoryRows(int maxRows) const
{
    QVector<QPair<QVector<Character>, bool>> result;
    if (!history || maxRows <= 0)
        return result;

    const int total = history->getLines();
    if (total <= 0)
        return result;

    const int start = (total > maxRows) ? (total - maxRows) : 0;
    const int count = total - start;
    result.reserve(count);

    for (int i = start; i < total; ++i) {
        const int len = history->getLineLen(i);
        QVector<Character> cells;
        if (len > 0) {
            cells.resize(len);
            history->getCells(i, 0, len, cells.data());
        }
        const bool wrapped = history->isWrappedLine(i);
        result.append(qMakePair(cells, wrapped));
    }

    return result;
}

void Screen::reset(bool clearScreen)
{
    setMode(MODE_Wrap  ); saveMode(MODE_Wrap  );  // wrap at end of margin
    resetMode(MODE_Origin); saveMode(MODE_Origin);  // position refers to [1,1]
    resetMode(MODE_Insert); saveMode(MODE_Insert);  // overstroke
    setMode(MODE_Cursor);                         // cursor visible
    resetMode(MODE_Screen);                         // screen not inverse
    resetMode(MODE_NewLine);

    _topMargin=0;
    _bottomMargin=lines-1;

    setDefaultRendition();
    saveCursor();

    if ( clearScreen )
        clear();
}

void Screen::clear()
{
    clearEntireScreen();
    home();
}

void Screen::backspace()
{
    cuX = qMin(columns-1,cuX); // nowrap!
    cuX = qMax(0,cuX-1);

    if (screenLines[cuY].size() < cuX+1)
        screenLines[cuY].resize(cuX+1);
}

void Screen::tab(int n)
{
    // note that TAB is a format effector (does not write ' ');
    if (n == 0) n = 1;
    while((n > 0) && (cuX < columns-1))
    {
        cursorRight(1);
        while((cuX < columns-1) && !tabStops[cuX])
            cursorRight(1);
        n--;
    }
}

void Screen::backtab(int n)
{
    // note that TAB is a format effector (does not write ' ');
    if (n == 0) n = 1;
    while((n > 0) && (cuX > 0))
    {
        cursorLeft(1); while((cuX > 0) && !tabStops[cuX]) cursorLeft(1);
        n--;
    }
}

void Screen::clearTabStops()
{
    for (int i = 0; i < columns; i++) tabStops[i] = false;
}

void Screen::changeTabStop(bool set)
{
    if (cuX >= columns) return;
    tabStops[cuX] = set;
}

void Screen::initTabStops()
{
    tabStops.resize(columns);

    // Arrg! The 1st tabstop has to be one longer than the other.
    // i.e. the kids start counting from 0 instead of 1.
    // Other programs might behave correctly. Be aware.
    for (int i = 0; i < columns; i++)
        tabStops[i] = (i%8 == 0 && i != 0);
}

void Screen::newLine()
{
    if (getMode(MODE_NewLine))
        toStartOfLine();
    index();
}

void Screen::checkSelection(int from, int to)
{
    if (selBegin == -1)
        return;
    int scr_TL = loc(0, history->getLines());
    //Clear entire selection if it overlaps region [from, to]
    if ( (selBottomRight >= (from+scr_TL)) && (selTopLeft <= (to+scr_TL)) )
        clearSelection();
}

static inline bool isRegionalIndicator(wchar_t c)
{
    return (c >= 0x1F1E6 && c <= 0x1F1FF); // for creating flag codes
}

void Screen::displayCharacter(wchar_t c)
{
    // Note that VT100 does wrapping BEFORE putting the character.
    // This has impact on the assumption of valid cursor positions.
    // We indicate the fact that a newline has to be triggered by
    // putting the cursor one right to the last column of the screen.

    int w = konsole_wcwidth(c);
    if (w < 0)
        return; // Non-printable character
    if (w == 0
        // Also, make an extended character with a pair of flag codes
        || (w == 1 && isRegionalIndicator(c)))
    {
        if (w == 0 && QChar(c).category() != QChar::Mark_NonSpacing)
            return;
        // Find previous "real character" to try to combine with
        int charToCombineWithX = qMin(cuX, screenLines[cuY].length());
        int charToCombineWithY = cuY;
        bool previousChar = true;
        do {
            if (charToCombineWithX > 0)
            {
                --charToCombineWithX;
            }
            else if (charToCombineWithY > 0 && lineProperties.at(charToCombineWithY - 1) & LINE_WRAPPED)
            { // Try previous line
                --charToCombineWithY;
                charToCombineWithX = screenLines[charToCombineWithY].length() - 1;
            }
            else
            {
                // Give up
                previousChar = false;
                break;
            }

            // Failsafe
            if (charToCombineWithX < 0)
            {
                previousChar = false;
                break;
            }
        } while (w == 0 && screenLines[charToCombineWithY][charToCombineWithX] == 0);

        if (!previousChar)
        {
            if (w == 0)
            {
                w = 2;
            }
            goto notcombine;
        }

        Character& currentChar = screenLines[charToCombineWithY][charToCombineWithX];

        if (w > 0 && !isRegionalIndicator(currentChar.character))
        {
            goto notcombine; // a single regional indicator (useless)
        }

        if ((currentChar.rendition & RE_EXTENDED_CHAR) == 0)
        {
            uint chars[2] = { static_cast<uint>(currentChar.character), static_cast<uint>(c) };
            currentChar.rendition |= RE_EXTENDED_CHAR;
            currentChar.character = ExtendedCharTable::instance.createExtendedChar(chars, 2);

            // when there is a pair of flag codes
            if (w > 0)
            {
                if (cuX + 1 > columns)
                {
                    if (getMode(MODE_Wrap))
                    {
                        lineProperties[cuY] = (LineProperty)(lineProperties[cuY] | LINE_WRAPPED);
                        nextLine();
                    }
                    else
                    {
                        cuX = columns - 1;
                    }
                }

                if (screenLines[cuY].size() < cuX + 1)
                {
                    screenLines[cuY].resize(cuX + 1);
                }

                // NOTE: This is needed for correct selection.
                Character& ch = screenLines[cuY][cuX];
                ch.character = 0;
                ch.foregroundColor = effectiveForeground;
                ch.backgroundColor = effectiveBackground;
                ch.rendition = effectiveRendition;

                if (getMode(MODE_Insert))
                {
                    insertChars(1);
                }

                lastPos = loc(cuX,cuY);
                checkSelection(lastPos, lastPos);
                lastDrawnChar = currentChar.character;

                cuX++;
            }
        }
        else
        {
            ushort extendedCharLength;
            const uint* oldChars = ExtendedCharTable::instance.lookupExtendedChar(currentChar.character, extendedCharLength);
            Q_ASSERT(oldChars);
            if (oldChars && extendedCharLength < 8)
            {
                Q_ASSERT(extendedCharLength > 1);
                Q_ASSERT(extendedCharLength < 65535); // redundant due to above check
                auto chars = std::make_unique<uint[]>(extendedCharLength + 1);
                std::copy_n(oldChars, extendedCharLength, chars.get());
                chars[extendedCharLength] = c;
                currentChar.character = ExtendedCharTable::instance.createExtendedChar(chars.get(), extendedCharLength + 1);
            }
        }
        return;
    }

notcombine:
    if (cuX + w > columns)
    {
        if (getMode(MODE_Wrap))
        {
            lineProperties[cuY] = (LineProperty)(lineProperties[cuY] | LINE_WRAPPED);
            nextLine();
        }
        else
        {
            cuX = columns-w;
        }
    }

    // ensure current line vector has enough elements
    int size = screenLines[cuY].size();
    if (size < cuX+w)
    {
        screenLines[cuY].resize(cuX+w);
    }

    if (getMode(MODE_Insert)) insertChars(w);

    lastPos = loc(cuX,cuY);

    // check if selection is still valid.
    checkSelection(lastPos, lastPos);

    Character& currentChar = screenLines[cuY][cuX];

    currentChar.character = c;
    currentChar.foregroundColor = effectiveForeground;
    currentChar.backgroundColor = effectiveBackground;
    currentChar.rendition = effectiveRendition;

    lastDrawnChar = c;

    int i = 0;
    int newCursorX = cuX + w--;
    while(w)
    {
        i++;

        if ( screenLines[cuY].size() < cuX + i + 1 )
            screenLines[cuY].resize(cuX+i+1);

        Character& ch = screenLines[cuY][cuX + i];
        ch.character = 0;
        ch.foregroundColor = effectiveForeground;
        ch.backgroundColor = effectiveBackground;
        ch.rendition = effectiveRendition;

        w--;
    }
    cuX = newCursorX;
}

void Screen::compose(const QString& /*compose*/)
{
    Q_ASSERT( 0 /*Not implemented yet*/ );

    /*  if (lastPos == -1)
        return;

        QChar c(image[lastPos].character);
        compose.prepend(c);
    //compose.compose(); ### FIXME!
    image[lastPos].character = compose[0].unicode();*/
}

int Screen::scrolledLines() const
{
    return _scrolledLines;
}
int Screen::droppedLines() const
{
    return _droppedLines;
}
void Screen::resetDroppedLines()
{
    _droppedLines = 0;
}
void Screen::resetScrolledLines()
{
    _scrolledLines = 0;
}

void Screen::scrollUp(int n)
{
    if (n == 0) n = 1; // Default
    // Skip addHistLine() when suppressHistoryGrowth is set. This is used by
    // Session::feedScrollback() during daemon-replay so the byte-stream replay
    // doesn't append duplicate rows already injected via appendHistoricalCells.
    if (_topMargin == 0 && !_suppressHistoryGrowth) addHistLine(); // history.history
    scrollUp(_topMargin, n);
}

QRect Screen::lastScrolledRegion() const
{
    return _lastScrolledRegion;
}

void Screen::scrollUp(int from, int n)
{
    if (n <= 0)
        return;
    if (from > _bottomMargin)
        return;
    if (from + n > _bottomMargin)
        n = _bottomMargin + 1 - from;

    _scrolledLines -= n;
    _lastScrolledRegion = QRect(0,_topMargin,columns-1,(_bottomMargin-_topMargin));

    //FIXME: make sure `topMargin', `bottomMargin', `from', `n' is in bounds.
    moveImage(loc(0,from),loc(0,from+n),loc(columns,_bottomMargin));
    clearImage(loc(0,_bottomMargin-n+1),loc(columns-1,_bottomMargin),' ');
}

void Screen::scrollDown(int n)
{
    if (n == 0) n = 1; // Default
    scrollDown(_topMargin, n);
}

void Screen::scrollDown(int from, int n)
{
    _scrolledLines += n;

    //FIXME: make sure `topMargin', `bottomMargin', `from', `n' is in bounds.
    if (n <= 0)
        return;
    if (from > _bottomMargin)
        return;
    if (from + n > _bottomMargin)
        n = _bottomMargin - from;
    moveImage(loc(0,from+n),loc(0,from),loc(columns-1,_bottomMargin-n));
    clearImage(loc(0,from),loc(columns-1,from+n-1),' ');
}

void Screen::setCursorYX(int y, int x)
{
    setCursorY(y); setCursorX(x);
}

void Screen::setCursorX(int x)
{
    if (x == 0) x = 1; // Default
    x -= 1; // Adjust
    cuX = qMax(0,qMin(columns-1, x));
}

void Screen::setCursorY(int y)
{
    if (y == 0) y = 1; // Default
    y -= 1; // Adjust
    cuY = qMax(0,qMin(lines  -1, y + (getMode(MODE_Origin) ? _topMargin : 0) ));
}

void Screen::home()
{
    cuX = 0;
    cuY = 0;
}

void Screen::toStartOfLine()
{
    cuX = 0;
}

int Screen::getCursorX() const
{
    return cuX;
}

int Screen::getCursorY() const
{
    return cuY;
}

void Screen::clearImage(int loca, int loce, char c)
{
    int scr_TL=loc(0,history->getLines());
    //FIXME: check positions

    //Clear entire selection if it overlaps region to be moved...
    if ( (selBottomRight > (loca+scr_TL) )&&(selTopLeft < (loce+scr_TL)) )
    {
        clearSelection();
    }

    int topLine = loca/columns;
    int bottomLine = loce/columns;

    Character clearCh(c,currentForeground,currentBackground,DEFAULT_RENDITION);

    //if the character being used to clear the area is the same as the
    //default character, the affected lines can simply be shrunk.
    bool isDefaultCh = (clearCh == Character());

    for (int y=topLine;y<=bottomLine;y++)
    {
        lineProperties[y] = 0;

        int endCol = ( y == bottomLine) ? loce%columns : columns-1;
        int startCol = ( y == topLine ) ? loca%columns : 0;

        QVector<Character>& line = screenLines[y];

        if ( isDefaultCh && endCol == columns-1 )
        {
            line.resize(startCol);
        }
        else
        {
            if (line.size() < endCol + 1)
                line.resize(endCol+1);

            Character* data = line.data();
            for (int i=startCol;i<=endCol;i++)
                data[i]=clearCh;
        }
    }
}

void Screen::moveImage(int dest, int sourceBegin, int sourceEnd)
{
    Q_ASSERT( sourceBegin <= sourceEnd );

    int lines=(sourceEnd-sourceBegin)/columns;

    //move screen image and line properties:
    //the source and destination areas of the image may overlap,
    //so it matters that we do the copy in the right order -
    //forwards if dest < sourceBegin or backwards otherwise.
    //(search the web for 'memmove implementation' for details)
    if (dest < sourceBegin)
    {
        for (int i=0;i<=lines;i++)
        {
            screenLines[ (dest/columns)+i ] = screenLines[ (sourceBegin/columns)+i ];
            lineProperties[(dest/columns)+i]=lineProperties[(sourceBegin/columns)+i];
        }
    }
    else
    {
        for (int i=lines;i>=0;i--)
        {
            screenLines[ (dest/columns)+i ] = screenLines[ (sourceBegin/columns)+i ];
            lineProperties[(dest/columns)+i]=lineProperties[(sourceBegin/columns)+i];
        }
    }

    if (lastPos != -1)
    {
        int diff = dest - sourceBegin; // Scroll by this amount
        lastPos += diff;
        if ((lastPos < 0) || (lastPos >= (lines*columns)))
            lastPos = -1;
    }

    // Adjust selection to follow scroll.
    if (selBegin != -1)
    {
        bool beginIsTL = (selBegin == selTopLeft);
        int diff = dest - sourceBegin; // Scroll by this amount
        int scr_TL=loc(0,history->getLines());
        int srca = sourceBegin+scr_TL; // Translate index from screen to global
        int srce = sourceEnd+scr_TL; // Translate index from screen to global
        int desta = srca+diff;
        int deste = srce+diff;

        if ((selTopLeft >= srca) && (selTopLeft <= srce))
            selTopLeft += diff;
        else if ((selTopLeft >= desta) && (selTopLeft <= deste))
            selBottomRight = -1; // Clear selection (see below)

        if ((selBottomRight >= srca) && (selBottomRight <= srce))
            selBottomRight += diff;
        else if ((selBottomRight >= desta) && (selBottomRight <= deste))
            selBottomRight = -1; // Clear selection (see below)

        if (selBottomRight < 0)
        {
            clearSelection();
        }
        else
        {
            if (selTopLeft < 0)
                selTopLeft = 0;
        }

        if (beginIsTL)
            selBegin = selTopLeft;
        else
            selBegin = selBottomRight;
    }
}

void Screen::clearToEndOfScreen()
{
    clearImage(loc(cuX,cuY),loc(columns-1,lines-1),' ');
}

void Screen::clearToBeginOfScreen()
{
    clearImage(loc(0,0),loc(cuX,cuY),' ');
}

void Screen::clearEntireScreen()
{
    // Erase the visible region in place. Scrollback is preserved and only grows
    // from natural newline-driven scrolling - matching macOS Terminal / iTerm2.
    // TUIs (Claude CLI, vim, htop) that redraw via CSI 2 J on the main screen
    // do not pollute scrollback with partial frames.
    clearImage(loc(0,0),loc(columns-1,lines-1),' ');
}

/*! fill screen with 'E'
  This is to aid screen alignment
  */

void Screen::helpAlign()
{
    clearImage(loc(0,0),loc(columns-1,lines-1),'E');
}

void Screen::clearToEndOfLine()
{
    clearImage(loc(cuX,cuY),loc(columns-1,cuY),' ');
}

void Screen::clearToBeginOfLine()
{
    clearImage(loc(0,cuY),loc(cuX,cuY),' ');
}

void Screen::clearEntireLine()
{
    clearImage(loc(0,cuY),loc(columns-1,cuY),' ');
}

void Screen::setRendition(int re)
{
    currentRendition |= re;
    updateEffectiveRendition();
}

void Screen::resetRendition(int re)
{
    currentRendition &= ~re;
    updateEffectiveRendition();
}

void Screen::setDefaultRendition()
{
    setForeColor(COLOR_SPACE_DEFAULT,DEFAULT_FORE_COLOR);
    setBackColor(COLOR_SPACE_DEFAULT,DEFAULT_BACK_COLOR);
    currentRendition   = DEFAULT_RENDITION;
    updateEffectiveRendition();
}

void Screen::setForeColor(int space, int color)
{
    currentForeground = CharacterColor(space, color);

    if ( currentForeground.isValid() )
        updateEffectiveRendition();
    else
        setForeColor(COLOR_SPACE_DEFAULT,DEFAULT_FORE_COLOR);
}

void Screen::setBackColor(int space, int color)
{
    currentBackground = CharacterColor(space, color);

    if ( currentBackground.isValid() )
        updateEffectiveRendition();
    else
        setBackColor(COLOR_SPACE_DEFAULT,DEFAULT_BACK_COLOR);
}

void Screen::clearSelection()
{
    selBottomRight = -1;
    selTopLeft = -1;
    selBegin = -1;
}

void Screen::getSelectionStart(int& column , int& line) const
{
    if ( selTopLeft != -1 )
    {
        column = selTopLeft % columns;
        line = selTopLeft / columns;
    }
    else
    {
        column = cuX + getHistLines();
        line = cuY + getHistLines();
    }
}
void Screen::getSelectionEnd(int& column , int& line) const
{
    if ( selBottomRight != -1 )
    {
        column = selBottomRight % columns;
        line = selBottomRight / columns;
    }
    else
    {
        column = cuX + getHistLines();
        line = cuY + getHistLines();
    }
}
void Screen::setSelectionStart(const int x, const int y, const bool mode)
{
    selBegin = loc(x,y);
    /* FIXME, HACK to correct for x too far to the right... */
    if (x == columns) selBegin--;

    selBottomRight = selBegin;
    selTopLeft = selBegin;
    blockSelectionMode = mode;
}

void Screen::setSelectionEnd( const int x, const int y)
{
    if (selBegin == -1)
        return;

    int endPos =  loc(x,y);

    if (endPos < selBegin)
    {
        selTopLeft = endPos;
        selBottomRight = selBegin;
    }
    else
    {
        /* FIXME, HACK to correct for x too far to the right... */
        if (x == columns)
            endPos--;

        selTopLeft = selBegin;
        selBottomRight = endPos;
    }

    // Normalize the selection in column mode
    if (blockSelectionMode)
    {
        int topRow = selTopLeft / columns;
        int topColumn = selTopLeft % columns;
        int bottomRow = selBottomRight / columns;
        int bottomColumn = selBottomRight % columns;

        selTopLeft = loc(qMin(topColumn,bottomColumn),topRow);
        selBottomRight = loc(qMax(topColumn,bottomColumn),bottomRow);
    }
}

bool Screen::isSelected( const int x,const int y) const
{
    bool columnInSelection = true;
    if (blockSelectionMode)
    {
        columnInSelection = x >= (selTopLeft % columns) &&
            x <= (selBottomRight % columns);
    }

    int pos = loc(x,y);
    return pos >= selTopLeft && pos <= selBottomRight && columnInSelection;
}

QString Screen::selectedText(bool preserveLineBreaks) const
{
    QString result;
    QTextStream stream(&result, QIODevice::ReadWrite);

    PlainTextDecoder decoder;
    decoder.begin(&stream);
    writeSelectionToStream(&decoder , preserveLineBreaks);
    decoder.end();

    return result;
}

bool Screen::isSelectionValid() const
{
    return selTopLeft >= 0 && selBottomRight >= 0;
}

void Screen::writeSelectionToStream(TerminalCharacterDecoder* decoder ,
        bool preserveLineBreaks) const
{
    if (!isSelectionValid())
        return;
    writeToStream(decoder,selTopLeft,selBottomRight,preserveLineBreaks);
}

void Screen::writeToStream(TerminalCharacterDecoder* decoder,
        int startIndex, int endIndex,
        bool preserveLineBreaks) const
{
    int top = startIndex / columns;
    int left = startIndex % columns;

    int bottom = endIndex / columns;
    int right = endIndex % columns;

    Q_ASSERT( top >= 0 && left >= 0 && bottom >= 0 && right >= 0 );

    for (int y=top;y<=bottom;y++)
    {
        int start = 0;
        if ( y == top || blockSelectionMode ) start = left;

        int count = -1;
        if ( y == bottom || blockSelectionMode ) count = right - start + 1;

        const bool appendNewLine = ( y != bottom );
        int copied = copyLineToStream( y,
                start,
                count,
                decoder,
                appendNewLine,
                preserveLineBreaks );

        // if the selection goes beyond the end of the last line then
        // append a new line character.
        //
        // this makes it possible to 'select' a trailing new line character after
        // the text on a line.
        if ( y == bottom &&
                copied < count    )
        {
            Character newLineChar('\n');
            decoder->decodeLine(&newLineChar,1,0);
        }
    }
}

int Screen::copyLineToStream(int line ,
        int start,
        int count,
        TerminalCharacterDecoder* decoder,
        bool appendNewLine,
        bool preserveLineBreaks) const
{
    //buffer to hold characters for decoding
    //the buffer is static to avoid initialising every
    //element on each call to copyLineToStream
    //(which is unnecessary since all elements will be overwritten anyway)
    static const int MAX_CHARS = 1024;
    static Character characterBuffer[MAX_CHARS];

    Q_ASSERT( count < MAX_CHARS );

    LineProperty currentLineProperties = 0;

    //determine if the line is in the history buffer or the screen image
    if (line < history->getLines())
    {
        const int lineLength = history->getLineLen(line);

        // ensure that start position is before end of line
        start = qMin(start,qMax(0,lineLength-1));

        // retrieve line from history buffer.  It is assumed
        // that the history buffer does not store trailing white space
        // at the end of the line, so it does not need to be trimmed here
        if (count == -1)
        {
            count = lineLength-start;
        }
        else
        {
            count = qMin(start+count,lineLength)-start;
        }

        // safety checks
        Q_ASSERT( start >= 0 );
        Q_ASSERT( count >= 0 );
        Q_ASSERT( (start+count) <= history->getLineLen(line) );

        history->getCells(line,start,count,characterBuffer);

        if ( history->isWrappedLine(line) )
            currentLineProperties |= LINE_WRAPPED;
    }
    else
    {
        if ( count == -1 )
            count = columns - start;

        Q_ASSERT( count >= 0 );

        const int screenLine = line-history->getLines();

        Character* data = screenLines[screenLine].data();
        int length = screenLines[screenLine].count();

        //retrieve line from screen image
        // clamp start/count to avoid reading past available characters
        if (start >= length) {
            count = 0;
            start = length;
        } else if (count != -1) {
            count = qMin(count, length - start);
        }

        for (int i=start; i < qMin(start+count,length); i++)
        {
            characterBuffer[i-start] = data[i];
        }

        // count cannot be any greater than remaining line length
        count = qBound(0,count,length-start);

        Q_ASSERT( screenLine < lineProperties.count() );
        currentLineProperties |= lineProperties[screenLine];
    }

    // add new line character at end
    const bool omitLineBreak = (currentLineProperties & LINE_WRAPPED) ||
        !preserveLineBreaks;

    if ( !omitLineBreak && appendNewLine && (count+1 < MAX_CHARS) )
    {
        characterBuffer[count] = '\n';
        count++;
    }

    //decode line and write to text stream
    decoder->decodeLine( (Character*) characterBuffer ,
            count, currentLineProperties );

    return count;
}

void Screen::writeLinesToStream(TerminalCharacterDecoder* decoder, int fromLine, int toLine) const
{
    writeToStream(decoder,loc(0,fromLine),loc(columns-1,toLine));
}

void Screen::addHistLine()
{
    // add line to history buffer
    // we have to take care about scrolling, too...

    if (!hasScroll())
        return;

    const bool wrapped = lineProperties[0] & LINE_WRAPPED;
    if (!_repaintFilter) {
        commitHistLine(screenLines[0], wrapped);
        return;
    }
    if (_repaintFilterStale)
        refillRepaintFilter();
    QVector<HistoryRepaintFilter::Line> lines;
    _repaintFilter->offer(screenLines[0], wrapped, lines);
    for (const HistoryRepaintFilter::Line& line : std::as_const(lines))
        commitHistLine(line.cells, line.wrapped);
}

void Screen::setSkipRepaintedHistory(bool on)
{
    if (on == (_repaintFilter != nullptr))
        return;
    if (on) {
        _repaintFilter = std::make_unique<HistoryRepaintFilter>();
        _repaintFilterStale = true;    // filled from the history there is now
    } else {
        flushHeldHistory();
        _repaintFilter.reset();
        _repaintFilterStale = false;
    }
}

bool Screen::hasHeldHistory() const
{
    return _repaintFilter && _repaintFilter->hasHeld();
}

quint64 Screen::heldHistoryGeneration() const
{
    return _repaintFilter ? _repaintFilter->generation() : 0;
}

void Screen::flushHeldHistory()
{
    if (!_repaintFilter || !_repaintFilter->hasHeld())
        return;
    QVector<HistoryRepaintFilter::Line> lines;
    _repaintFilter->takeHeld(lines);
    if (!hasScroll())
        return;
    for (const HistoryRepaintFilter::Line& line : std::as_const(lines))
        commitHistLine(line.cells, line.wrapped);
    _lateHistoryLines += int(lines.size());
}

// Only ever called with nothing held: every place that marks the filter stale
// commits or discards the held lines first.
void Screen::refillRepaintFilter()
{
    _repaintFilterStale = false;
    _repaintFilter->clear();
    const int total = history->getLines();
    QVector<Character> cells;
    for (int line = qMax(0, total - HistoryRepaintFilter::kWindow); line < total; ++line) {
        const int length = history->getLineLen(line);
        cells.resize(length);
        if (length > 0)
            history->getCells(line, 0, length, cells.data());
        _repaintFilter->record(cells.constData(), length, history->isWrappedLine(line));
    }
}

void Screen::commitHistLine(const QVector<Character>& cells, bool wrapped)
{
    {
        int oldHistLines = history->getLines();

        history->addCellsVector(cells);
        history->addLine(wrapped);

        int newHistLines = history->getLines();

        // History was just mutated: bump the append counter unconditionally
        // (the row landed in HistoryScroll regardless of whether the buffer
        // was full and rotated). When the buffer was full and the oldest
        // line aged out, also bump the dropped counter so the Mac-authoritative
        // push pipeline knows the previous snapshot's indices shifted and a
        // pure DELTA_APPEND is no longer safe.
        ++_histAppendCounter;
        if (newHistLines == oldHistLines)
            ++_histDroppedCounter;

        bool beginIsTL = (selBegin == selTopLeft);

        // If the history is full, increment the count
        // of dropped lines
        if ( newHistLines == oldHistLines )
            _droppedLines++;

        // Adjust selection for the new point of reference
        if (newHistLines > oldHistLines)
        {
            if (selBegin != -1)
            {
                selTopLeft += columns;
                selBottomRight += columns;
            }
        }

        if (selBegin != -1)
        {
            // Scroll selection in history up
            int top_BR = loc(0, 1+newHistLines);

            if (selTopLeft < top_BR)
                selTopLeft -= columns;

            if (selBottomRight < top_BR)
                selBottomRight -= columns;

            if (selBottomRight < 0)
                clearSelection();
            else
            {
                if (selTopLeft < 0)
                    selTopLeft = 0;
            }

            if (beginIsTL)
                selBegin = selTopLeft;
            else
                selBegin = selBottomRight;
        }
    }

}

int Screen::getHistLines() const
{
    return history->getLines();
}

void Screen::appendHistoricalCells(const QVector<Character> &cells, bool wrapped)
{
    if (!hasScroll())
        return;

    // Restored rows go after anything held, and are read into the repaint
    // filter with the rest of history before the next live line.
    if (_repaintFilter) {
        flushHeldHistory();
        _repaintFilterStale = true;
    }

    int oldHistLines = history->getLines();

    history->addCellsVector(cells);
    history->addLine(wrapped);

    int newHistLines = history->getLines();

    // Mirror addHistLine()'s mutation tracking — feedScrollback() seeding
    // historical rows is functionally identical to live history growth from
    // the perspective of remote clients mirroring our HistoryScroll. We
    // intentionally bump even during seed because Session::feedScrollback
    // runs before any remote is attached; the counter reflects "what's in
    // HistoryScroll right now" so the first SNAPSHOT push captures the
    // restored content correctly.
    ++_histAppendCounter;
    if (newHistLines == oldHistLines)
        ++_histDroppedCounter;

    // Mirror addHistLine()'s selection-marker shift: if the caller had an
    // active selection in history, growing history by one row means the
    // logical (line, column) location of every existing history cell shifts
    // by +1 row in the visible scrollback. We don't shift screenLines or
    // touch the cursor — feedScrollback() restores the visible screen via
    // emulator replay AFTER all history has been seeded.
    bool beginIsTL = (selBegin == selTopLeft);

    if (newHistLines == oldHistLines)
        _droppedLines++;

    if (newHistLines > oldHistLines)
    {
        if (selBegin != -1)
        {
            selTopLeft += columns;
            selBottomRight += columns;
        }
    }

    if (selBegin != -1)
    {
        int top_BR = loc(0, 1 + newHistLines);
        if (selTopLeft < top_BR)
            selTopLeft -= columns;
        if (selBottomRight < top_BR)
            selBottomRight -= columns;
        if (selBottomRight < 0)
            clearSelection();
        else if (selTopLeft < 0)
            selTopLeft = 0;
        if (beginIsTL)
            selBegin = selTopLeft;
        else
            selBegin = selBottomRight;
    }
}

void Screen::setScroll(const HistoryType& t , bool copyPreviousScroll)
{
    clearSelection();

    // Held lines go with the history they were headed for: carried over with
    // it, or gone when it is emptied (\e[3J, Clear Scrollback).
    if (_repaintFilter) {
        if (copyPreviousScroll)
            flushHeldHistory();
        else
            _repaintFilter->clear();
        _repaintFilterStale = true;
    }

    if ( copyPreviousScroll )
        history = t.scroll(history);
    else
    {
        HistoryScroll* oldScroll = history;
        history = t.scroll(nullptr);
        delete oldScroll;
    }

    // Non-append history mutation: HistoryScroll was rebuilt or wiped (e.g.
    // Emulation::clearHistory triggered by \e[3J). The Mac-authoritative
    // push pipeline observes this counter and emits a SNAPSHOT (epoch++)
    // whenever it advances, replacing the client-side scrollback mirror wholesale.
    ++_histRebuiltCounter;
}

bool Screen::hasScroll() const
{
    return history->hasScroll();
}

const HistoryType& Screen::getScroll() const
{
    return history->getType();
}

void Screen::setLineProperty(LineProperty property , bool enable)
{
    if ( enable )
        lineProperties[cuY] = (LineProperty)(lineProperties[cuY] | property);
    else
        lineProperties[cuY] = (LineProperty)(lineProperties[cuY] & ~property);
}
void Screen::fillWithDefaultChar(Character* dest, int count)
{
    for (int i=0;i<count;i++)
        dest[i] = defaultChar;
}
