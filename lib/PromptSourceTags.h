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

#ifndef PROMPTSOURCETAGS_H
#define PROMPTSOURCETAGS_H

#include <QHash>
#include <QMultiHash>
#include <QString>
#include <QVector>

namespace Konsole {

class Screen;

// A prompt Claude Code was given in a session, and who typed it, as the daemon
// reports it (MSG_PROMPT_SOURCE). The daemon keeps a session's last
// PROMPT_SOURCE_MAX prompts: a device's and everyone else's.
struct PromptSource {
    bool fromDevice = false;  // a paired device typed it
    QString deviceName;       // with fromDevice: the device's name, plain text
    QString text;             // the prompt, or only its start when !whole
    bool whole = false;
};

// A device's prompt where Claude Code drew it.
struct PromptTag {
    int line = 0;             // its first row, numbered as Screen::getImage() numbers lines
    QVector<int> ends;        // for each of its rows: the column after the last character on it
    int below = -1;           // the same for the line right under it; -1 when there is none
    QString deviceName;
};

// Finds, in a terminal's lines, the prompts the daemon says a paired device
// typed, for the terminal to tag them "from <device>".
//
// Claude Code draws a prompt it was given (2.1.332, as captured) as "❯" and a
// plain space in columns 0 and 1, then the prompt; its further rows, wrapped or
// lines of their own, are indented by two. Its input box looks alike and is not
// one: "❯" and a no-break space, under a rule. A prompt is known by its text:
// read from a "❯ " row down as one text, spaces and line breaks left out, the
// rows must hold the prompt's text whole and end with it at the end of a row --
// or, for a prompt the daemon kept only the start of, begin with it.
//
// The same text may be drawn many times ("yes", "continue"), typed by different
// people, and the lines may hold prompts the daemon no longer keeps or never
// saw. So prompts and the rows that draw them are matched in order, from the
// last drawn up: each with the newest prompt its text holds that is older than
// the prompt matched below it, the longest such text should several fit. Only a
// match with a device's prompt is a tag. Rows matched with nothing, or with a
// prompt the Mac typed, are no device's: a tag is never put where that cannot be
// told.
//
// History lines never change once they are there, so where prompts start in
// them, and what those wholly in history say, is kept from one scan to the next;
// a scan reads only history lines no scan has read, and the screen's lines.
class PromptTagFinder {
public:
    // Rows of one prompt read at most, and how far above the first line a scan
    // is asked for a prompt can start and still reach it.
    static constexpr int kMaxPromptRows = 64;

    // Takes the session's prompts, oldest first. With none a device's
    // (hasDeviceSources()), there is nothing to find and scan() finds nothing.
    void setSources(const QVector<PromptSource> &sources);
    bool hasDeviceSources() const { return _deviceSources > 0; }

    // Finds the device's prompts drawn in `screen` from line `fromLine` down to
    // its last line, history then screen as Screen::getImage() numbers them.
    void scan(const Screen *screen, int fromLine);
    const QVector<PromptTag> &tags() const { return _tags; }

    // Forgets every line read: the history is not the one read any more.
    void reset();

private:
    // The rows from a "❯ " row down, as one text.
    struct Block {
        QString text;             // spaces and line breaks left out
        QVector<int> rowEnds;     // text.size() after each row
        QVector<int> rowColumns;  // for each row: the column after its last character
    };
    struct Key {
        QString text;             // the prompt's text, spaces and line breaks left out
        bool fromDevice = false;
        QString deviceName;
    };

    Block readBlock(const Screen *screen, int line, int *linesRead) const;
    bool startsPrompt(const Screen *screen, int line) const;
    void scanHistory(const Screen *screen, qint64 from, qint64 to);

    QVector<Key> _keys;
    QMultiHash<size_t, int> _wholeKeys;   // hash of a whole prompt's text -> index into _keys
    QVector<int> _startKeys;              // the prompts the daemon kept only the start of
    int _deviceSources = 0;

    // History lines are known here by their ordinal: how many lines the screen
    // had put in its history before them (Screen::historyAppendCounter() minus
    // its history lines, plus the line). Unlike a line's number, it stays the
    // same as older lines are dropped and newer ones come.
    const Screen *_screen = nullptr;
    int _rebuilt = 0;                     // Screen::historyRebuiltCounter() when they were read
    qint64 _readFrom = 0, _readTo = 0;    // the history ordinals read: [_readFrom, _readTo)
    QVector<qint64> _starts;              // ordinals of the history lines a prompt starts on, in order
    QHash<qint64, Block> _historyBlocks;  // what a prompt wholly in history says, by its start's ordinal

    QVector<PromptTag> _tags;
};

}

#endif
