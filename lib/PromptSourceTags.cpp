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

#include "PromptSourceTags.h"

#include "Character.h"
#include "Screen.h"
#include "konsole_wcwidth.h"
#include "local_protocol.h"

#include <QVarLengthArray>

#include <algorithm>
#include <utility>

namespace Konsole {

namespace {

constexpr wchar_t kPointer = 0x276F;   // ❯, the pointer Claude Code draws a prompt with
constexpr wchar_t kRule = 0x2500;      // ─, the rules of its input box

// How far above the last line a scan looks at most. A window scrolled further
// up than this shows no tags: the prompts under it are not all known.
constexpr int kMaxScanLines = 200000;

// A text read this far is long enough to tell any prompt the daemon sends:
// PROMPT_SOURCE_TEXT_MAX bytes of UTF-8 make at most as many UTF-16 units.
constexpr int kTextEnough = int(PROMPT_SOURCE_TEXT_MAX) + 1;

// Left out of a prompt's text on both sides: a wrap eats some spaces and keeps
// others, and a line break is only a row's end on the screen.
bool isSpace(uint point)
{
    return point == ' ' || point == '\t' || point == '\n' || point == '\r' || point == '\v' || point == '\f'
           || point == 0x00A0;
}

void appendPoint(QString &text, uint point)
{
    if (isSpace(point) || point < 0x20 || point == 0x7F)
        return;
    if (QChar::requiresSurrogates(point)) {
        text.append(QChar(QChar::highSurrogate(point)));
        text.append(QChar(QChar::lowSurrogate(point)));
    } else {
        text.append(QChar(char16_t(point)));
    }
}

// A prompt's text as the daemon sent it, read the way the screen is.
QString keyText(const QString &text)
{
    QString out;
    out.reserve(text.size());
    for (const char32_t point : text.toUcs4())
        appendPoint(out, point);
    return out;
}

bool blank(const Character &c)
{
    return !(c.rendition & RE_EXTENDED_CHAR) && (c.character == 0 || c.character == L' ' || c.character == 0x00A0);
}

bool holds(const Character &c, wchar_t point)
{
    return !(c.rendition & RE_EXTENDED_CHAR) && c.character == point;
}

// Appends what `cells` show from column `from` on to `text`. Returns the column
// after the last character, or `from` when there is none.
int appendRow(const Character *cells, int from, int columns, QString &text)
{
    int end = from;
    for (int x = from; x < columns; ++x) {
        const Character &c = cells[x];
        if (c.rendition & RE_EXTENDED_CHAR) {
            ushort length = 0;
            const uint *points = ExtendedCharTable::instance.lookupExtendedChar(c.character, length);
            if (points && length > 0) {
                for (ushort i = 0; i < length; ++i)
                    appendPoint(text, points[i]);
                end = x + (konsole_wcwidth(static_cast<wchar_t>(points[0])) == 2 ? 2 : 1);
            }
            continue;
        }
        if (blank(c))
            continue;
        appendPoint(text, static_cast<uint>(c.character));
        end = x + (konsole_wcwidth(c.character) == 2 ? 2 : 1);
    }
    return qMin(end, columns);
}

}  // namespace

void PromptTagFinder::setSources(const QVector<PromptSource> &sources)
{
    _keys.clear();
    _wholeKeys.clear();
    _startKeys.clear();
    _deviceSources = 0;
    _tags.clear();
    _keys.reserve(sources.size());
    for (const PromptSource &source : sources) {
        Key key;
        key.text = keyText(source.text);
        key.fromDevice = source.fromDevice;
        key.deviceName = source.deviceName;
        const int index = _keys.size();
        _keys.append(key);
        if (key.text.isEmpty())
            continue;   // nothing to know it by: it holds its place in the order only
        if (source.whole)
            _wholeKeys.insert(qHash(QStringView(key.text)), index);
        else
            _startKeys.append(index);
        if (key.fromDevice)
            ++_deviceSources;
    }
}

void PromptTagFinder::reset()
{
    _screen = nullptr;
    _rebuilt = 0;
    _readFrom = _readTo = 0;
    _starts.clear();
    _historyBlocks.clear();
    _tags.clear();
}

// Whether a prompt Claude Code was given starts on `line`: "❯" and a plain space
// in columns 0 and 1, and no rule on the row above, as there is over its input box.
bool PromptTagFinder::startsPrompt(const Screen *screen, int line) const
{
    Character start[2];
    screen->getLineStart(start, 2, line);
    if (!holds(start[0], kPointer) || !holds(start[1], L' '))
        return false;
    if (line == 0)
        return true;
    const int columns = screen->getColumns();
    QVarLengthArray<Character, 256> above(columns);
    screen->getLineStart(above.data(), columns, line - 1);
    if (!holds(above[0], kRule))
        return true;
    for (int x = 1; x < columns; ++x)
        if (!holds(above[x], kRule) && !blank(above[x]))
            return true;
    return false;
}

// The prompt that starts on `line`: its first row from column 2, then the rows
// under it that start with two blanks, as Claude Code indents a prompt's further
// rows -- blank rows too, which a prompt of several paragraphs has. It ends at a
// row with anything in column 0 or 1, or once its text is long enough for any
// prompt. `linesRead` is how many lines it looked at, that last row included.
PromptTagFinder::Block PromptTagFinder::readBlock(const Screen *screen, int line, int *linesRead) const
{
    Block block;
    const int total = screen->getHistLines() + screen->getLines();
    const int columns = screen->getColumns();
    QVarLengthArray<Character, 256> cells(columns);
    int row = 0;
    while (row < kMaxPromptRows && line + row < total) {
        screen->getLineStart(cells.data(), columns, line + row);
        ++row;
        if (row > 1 && (!blank(cells[0]) || (columns > 1 && !blank(cells[1]))))
            break;   // not the prompt's
        block.rowColumns.append(appendRow(cells.data(), row == 1 ? 2 : 0, columns, block.text));
        block.rowEnds.append(block.text.size());
        if (block.text.size() >= kTextEnough)
            break;
    }
    *linesRead = row;
    return block;
}

// Finds where prompts start on the history lines of ordinals [from, to).
void PromptTagFinder::scanHistory(const Screen *screen, qint64 from, qint64 to)
{
    const qint64 base = qint64(screen->historyAppendCounter()) - screen->getHistLines();
    QVector<qint64> found;
    for (qint64 ordinal = from; ordinal < to; ++ordinal)
        if (startsPrompt(screen, int(ordinal - base)))
            found.append(ordinal);
    if (found.isEmpty())
        return;
    // [from, to) lies wholly before or wholly after what was read.
    if (_starts.isEmpty() || found.first() > _starts.last())
        _starts.append(found);
    else
        _starts = found + _starts;
}

void PromptTagFinder::scan(const Screen *screen, int fromLine)
{
    _tags.clear();
    if (!screen || !hasDeviceSources())
        return;

    const int hist = screen->getHistLines();
    const int total = hist + screen->getLines();
    const qint64 base = qint64(screen->historyAppendCounter()) - hist;   // the ordinal of history line 0
    fromLine = qBound(0, qMax(fromLine, total - kMaxScanLines), total);

    // What was read stands while the history has only lost its oldest lines and
    // gained newer ones since.
    if (screen != _screen || screen->historyRebuiltCounter() != _rebuilt || _readTo > base + hist) {
        reset();
        _screen = screen;
        _rebuilt = screen->historyRebuiltCounter();
        _readFrom = _readTo = base;
    }
    if (_readFrom < base) {
        const auto kept = std::lower_bound(_starts.begin(), _starts.end(), base);
        for (auto it = _starts.begin(); it != kept; ++it)
            _historyBlocks.remove(*it);
        _starts.erase(_starts.begin(), kept);
        _readFrom = base;
        _readTo = qMax(_readTo, base);
    }
    const qint64 needFrom = base + qMin(fromLine, hist);
    const qint64 needTo = base + hist;
    if (_readFrom == _readTo || _readTo < needFrom) {   // nothing read that joins what is needed
        _starts.clear();
        _historyBlocks.clear();
        _readFrom = _readTo = needFrom;
    }
    if (needFrom < _readFrom) {
        scanHistory(screen, needFrom, _readFrom);
        _readFrom = needFrom;
    }
    if (_readTo < needTo) {
        scanHistory(screen, _readTo, needTo);
        _readTo = needTo;
    }

    // Every prompt drawn from fromLine down, in order.
    QVector<std::pair<int, Block>> drawn;
    for (auto it = std::lower_bound(_starts.cbegin(), _starts.cend(), base + fromLine); it != _starts.cend(); ++it) {
        const int line = int(*it - base);
        const auto cached = _historyBlocks.constFind(*it);
        if (cached != _historyBlocks.cend()) {
            drawn.append({line, *cached});
            continue;
        }
        int linesRead = 0;
        Block block = readBlock(screen, line, &linesRead);
        if (line + linesRead <= hist)
            _historyBlocks.insert(*it, block);   // all of it is history: it will read the same
        drawn.append({line, std::move(block)});
    }
    for (int line = qMax(fromLine, hist); line < total; ++line) {
        if (!startsPrompt(screen, line))
            continue;
        int linesRead = 0;
        drawn.append({line, readBlock(screen, line, &linesRead)});
    }

    // Match them, from the last drawn up, each with the newest prompt it can be
    // that is older than the one matched under it: of those, the longest.
    int olderThan = _keys.size();
    for (int i = drawn.size() - 1; i >= 0 && olderThan > 0; --i) {
        const Block &block = drawn[i].second;
        int best = -1, bestLength = 0, bestRows = 0;
        const auto consider = [&](int key, int length, int rows) {
            if (key >= olderThan)
                return;
            if (length > bestLength || (length == bestLength && key > best)) {
                best = key;
                bestLength = length;
                bestRows = rows;
            }
        };
        for (int row = 0; row < block.rowEnds.size(); ++row) {   // a whole prompt ends where a row does
            const int length = block.rowEnds[row];
            if (length == 0 || (row > 0 && length == block.rowEnds[row - 1]))
                continue;
            const QStringView text = QStringView(block.text).left(length);
            const auto range = _wholeKeys.equal_range(qHash(text));
            for (auto it = range.first; it != range.second; ++it)
                if (_keys[*it].text == text)
                    consider(*it, length, row + 1);
        }
        for (const int key : _startKeys) {   // a prompt's start, anywhere in a row
            const QString &start = _keys[key].text;
            if (!block.text.startsWith(start))
                continue;
            int rows = 1;
            while (block.rowEnds[rows - 1] < start.size())
                ++rows;
            consider(key, start.size(), rows);
        }
        if (best < 0)
            continue;
        olderThan = best;
        const Key &key = _keys[best];
        if (!key.fromDevice)
            continue;
        PromptTag tag;
        tag.line = drawn[i].first;
        tag.ends = block.rowColumns.mid(0, bestRows);
        // The line under the prompt, for a tag none of its rows has room for: a
        // blank row read with it, else the line itself, whatever starts it.
        const int under = tag.line + bestRows;
        if (bestRows < block.rowColumns.size()) {
            tag.below = block.rowColumns[bestRows];
        } else if (under < screen->getHistLines() + screen->getLines()) {
            const int columns = screen->getColumns();
            QVarLengthArray<Character, 256> cells(columns);
            screen->getLineStart(cells.data(), columns, under);
            QString unused;
            tag.below = appendRow(cells.data(), 0, columns, unused);
        }
        tag.deviceName = key.deviceName;
        _tags.append(tag);
    }
    std::reverse(_tags.begin(), _tags.end());
}

}
