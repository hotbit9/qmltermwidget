/*
    Copyright 2007-2008 Robert Knight <robertknight@gmail.com>
    Copyright 1997,1998 by Lars Doelle <lars.doelle@on-line.de>
    Copyright 1996 by Matthias Ettrich <ettrich@kde.org>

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
#include "Emulation.h"
#include "konsole_wcwidth.h"

// System
#include <cstdio>
#include <cstdlib>
#include <unistd.h>
#include <string>

// Qt
#include <QApplication>
#include <QClipboard>
#include <QHash>
#include <QKeyEvent>
#include <QRegularExpression>
#include <QTextStream>
#include <QThread>
#include <QVarLengthArray>

#include <QTime>

// Konsole
#include "KeyboardTranslator.h"
#include "Screen.h"
#include "TerminalCharacterDecoder.h"
#include "ScreenWindow.h"
#include "Session.h"
#include "TerminalDisplay.h"

using namespace Konsole;

Emulation::Emulation() :
  _currentScreen(nullptr),
  _keyTranslator(nullptr),
  _usesMouse(false),
  _bracketedPasteMode(false),
  _alternateScreen(false),
  _toUtf16(QStringConverter::Utf8)
{
  // create screens with a default size
  _screen[0] = new Screen(40,80);
  _screen[1] = new Screen(40,80);
  _screen[1]->setAlternateScreen(true);
  _screen[1]->shareLinks(*_screen[0]);
  _currentScreen = _screen[0];

  QObject::connect(&_bulkTimer1, &QTimer::timeout, this, &Konsole::Emulation::showBulk);
  QObject::connect(&_bulkTimer2, &QTimer::timeout, this, &Konsole::Emulation::showBulk);
  _heldHistoryTimer.setSingleShot(true);
  QObject::connect(&_heldHistoryTimer, &QTimer::timeout, this, [this] { heldHistoryTimeout(); });

  // listen for mouse status changes
  connect(this, &Konsole::Emulation::programUsesMouseChanged,
          this, &Konsole::Emulation::usesMouseChanged);
  connect(this, &Konsole::Emulation::programBracketedPasteModeChanged,
          this, &Konsole::Emulation::bracketedPasteModeChanged);
  connect(this, &Konsole::Emulation::programAlternateScreenChanged,
          this, &Konsole::Emulation::alternateScreenChanged);

  connect(this, &Emulation::cursorChanged, this, [this] (KeyboardCursorShape cursorShape, bool blinkingCursorEnabled) {
    emit titleChanged( 50, QString(QLatin1String("CursorShape=%1;BlinkingCursorEnabled=%2"))
                               .arg(static_cast<int>(cursorShape)).arg(blinkingCursorEnabled) );
  });
}

bool Emulation::programUsesMouse() const
{
    return _usesMouse;
}

void Emulation::usesMouseChanged(bool usesMouse)
{
    _usesMouse = usesMouse;
}

bool Emulation::programBracketedPasteMode() const
{
    return _bracketedPasteMode;
}

void Emulation::bracketedPasteModeChanged(bool bracketedPasteMode)
{
    _bracketedPasteMode = bracketedPasteMode;
}

bool Emulation::programAlternateScreen() const
{
    return _alternateScreen;
}

void Emulation::setSuppressPrimaryHistoryGrowth(bool suppress)
{
    // _screen[0] is always the primary screen (see Emulation.h class layout).
    // Skip if the screen array isn't set up yet, defensive only — the array
    // is constructed in the Emulation ctor before any public caller can
    // reach this method.
    if (_screen[0])
        _screen[0]->setSuppressHistoryGrowth(suppress);
}

void Emulation::setSkipRepaintedHistory(bool on)
{
    if (!_screen[0] || _screen[0]->skipRepaintedHistory() == on)
        return;
    _screen[0]->setSkipRepaintedHistory(on);  // off: decides about what was held
    if (!on) {
        _heldHistoryTimer.stop();
        notifyHistoryChangesIfAny();
        bufferedUpdate();
    }
}

void Emulation::flushHeldHistory()
{
    _heldHistoryTimer.stop();
    if (!_screen[0] || !_screen[0]->hasHeldHistory())
        return;
    _screen[0]->flushHeldHistory();
    notifyHistoryChangesIfAny();
    bufferedUpdate();
}

// Held lines wait while a repaint arrives, which takes a few reads at most.
static const int kHeldHistoryMs = 250;

void Emulation::armHeldHistoryTimer()
{
    if (_heldHistoryTimer.isActive() || !_screen[0] || !_screen[0]->hasHeldHistory())
        return;
    _heldHistoryGeneration = _screen[0]->heldHistoryGeneration();
    _heldHistoryTimer.start(kHeldHistoryMs);
}

void Emulation::heldHistoryTimeout()
{
    if (!_screen[0] || !_screen[0]->hasHeldHistory())
        return;
    // Lines went into history or were left out since the timer started, and
    // the oldest held line now came later: give it its own interval. Each
    // line is held for at most two intervals; those of a print that may repeat
    // older text, until it is over (see HistoryReprint in Screen.cpp).
    if (_screen[0]->heldHistoryGeneration() != _heldHistoryGeneration) {
        _heldHistoryGeneration = _screen[0]->heldHistoryGeneration();
        _heldHistoryTimer.start(kHeldHistoryMs);
        return;
    }
    flushHeldHistory();
}

int Emulation::primaryHistoryLineCount() const
{
    return _screen[0] ? _screen[0]->getHistLines() : 0;
}

bool Emulation::dropBlankPrimaryHistory()
{
    const int lines = primaryHistoryLineCount();
    if (lines == 0)
        return true;
    QVector<Character> cells(_screen[0]->getColumns());
    for (int line = 0; line < lines; ++line) {
        _screen[0]->getLineStart(cells.data(), int(cells.size()), line);
        for (const Character& cell : std::as_const(cells)) {
            if (cell.character != L' ' && cell.character != 0)
                return false;
        }
    }
    clearHistory();
    return true;
}

int Emulation::keepOlderHistory(const QVector<QPair<QVector<Character>, bool>>& saved, int savedColumns)
{
    if (!_screen[0])
        return 0;
    const int kept = _screen[0]->keepOlderHistory(saved, savedColumns);
    if (kept > 0) {
        notifyHistoryChangesIfAny();
        bufferedUpdate();
    }
    return kept;
}

Screen* Emulation::primaryScreen() const
{
    // _screen[0] is always the primary screen (see Emulation.h class layout).
    return _screen[0];
}

void Emulation::notifyHistoryChangesIfAny()
{
    // Only the primary screen's HistoryScroll is forwarded to remote
    // clients — the alternate screen has no scrollback, so changes there
    // are irrelevant to the Mac-authoritative push pipeline.
    if (!_screen[0])
        return;

    const int curAppend  = _screen[0]->historyAppendCounter();
    const int curRebuilt = _screen[0]->historyRebuiltCounter();
    const int curDropped = _screen[0]->historyDroppedCounter();

    const bool rebuilt = (curRebuilt != _lastHistRebuiltCounter);
    const int  appendDelta = curAppend - _lastHistAppendCounter;
    const bool dropped = (curDropped != _lastHistDroppedCounter);

    // Snapshot the new mark BEFORE emitting so re-entrant signal handlers
    // observing further mutations from inside their own slots don't see
    // stale "last seen" values.
    _lastHistAppendCounter  = curAppend;
    _lastHistRebuiltCounter = curRebuilt;
    _lastHistDroppedCounter = curDropped;

    // Non-append rebuild wins: resize / clearHistory / setScroll all
    // invalidate every previously-pushed row index, so even if appends
    // also fired we must SNAPSHOT (the snapshot covers the appended rows
    // anyway).
    if (rebuilt) {
        emit historyRebuilt();
        return;
    }

    // Ring-buffer rotation: the oldest line aged out to make room for a
    // newer append. The client's mirror is keyed by row position relative to the
    // last snapshot; rotating breaks that invariant the same way a
    // non-append rebuild would. Promote to a SNAPSHOT.
    if (dropped) {
        emit historyRebuilt();
        return;
    }

    if (appendDelta > 0) {
        emit historyAppended(appendDelta, _screen[0]->getHistLines());
    }
}

void Emulation::alternateScreenChanged(bool alternateScreen)
{
    _alternateScreen = alternateScreen;
}

ScreenWindow* Emulation::createWindow()
{
    ScreenWindow* window = new ScreenWindow();
    window->setScreen(_currentScreen);
    _windows << window;
    ExtendedCharTable::instance.windows << window;

    connect(window, &Konsole::ScreenWindow::selectionChanged,
            this, &Konsole::Emulation::bufferedUpdate);

    connect(this, &Konsole::Emulation::outputChanged,
            window, &Konsole::ScreenWindow::notifyOutputChanged);

    connect(this, &Emulation::handleCommandFromKeyboard,
            window, &ScreenWindow::handleCommandFromKeyboard);
    connect(this, &Emulation::outputFromKeypressEvent,
            window, &ScreenWindow::scrollToEnd);

    return window;
}

void Emulation::removeWindow(ScreenWindow *window)
{
    if (!_windows.removeOne(window))
        return;
    ExtendedCharTable::instance.windows.remove(window);
    delete window;
}

Emulation::~Emulation()
{
  QListIterator<ScreenWindow*> windowIter(_windows);
  while (windowIter.hasNext())
  {
    auto win = windowIter.next();
    ExtendedCharTable::instance.windows.remove(win);
    delete win;
  }

  delete _screen[0];
  delete _screen[1];
}

void Emulation::setScreen(int n)
{
  Screen *old = _currentScreen;
  _currentScreen = _screen[n & 1];
  if (_currentScreen != old)
  {
     // a link is not left open on a screen that is not shown
     old->setCurrentLink();

     // tell all windows onto this emulation to switch to the newly active screen
     for(ScreenWindow* window : std::as_const(_windows))
         window->setScreen(_currentScreen);
  }
}

void Emulation::clearHistory()
{
    _screen[0]->setScroll( _screen[0]->getScroll() , false );
    // setScroll() bumped the rebuilt counter — emit historyRebuilt() now
    // so the Mac-authoritative push pipeline issues a SNAPSHOT (epoch++)
    // before any subsequent receiveData() can grow history under a new
    // (and incompatible) baseline.
    notifyHistoryChangesIfAny();
}
// The SGR parameter(s) for `color`, foreground or background.
static QByteArray sgrColor(const CharacterColor &color, bool foreground)
{
    // CharacterColor keeps its fields private: _colorSpace, _u, _v, _w, as
    // four bytes in a row (Session.cpp's writeCharacterColor reads them so).
    quint8 raw[4];
    static_assert(sizeof(CharacterColor) == 4, "CharacterColor must be 4 bytes");
    memcpy(raw, &color, 4);
    switch (raw[0]) {
    case COLOR_SPACE_SYSTEM:
        return QByteArray::number((raw[2] ? (foreground ? 90 : 100) : (foreground ? 30 : 40)) + (raw[1] & 7));
    case COLOR_SPACE_256:
        return (foreground ? "38;5;" : "48;5;") + QByteArray::number(raw[1]);
    case COLOR_SPACE_RGB:
        return (foreground ? "38;2;" : "48;2;") + QByteArray::number(raw[1]) + ';' + QByteArray::number(raw[2])
            + ';' + QByteArray::number(raw[3]);
    default:
        return foreground ? "39" : "49";
    }
}

// The SGR sequence for `c`'s rendition and colors, from none.
static QByteArray sgrPen(const Character &c)
{
    QByteArray out("\x1b[0");
    if (c.rendition & RE_BOLD) out += ";1";
    if (c.rendition & RE_FAINT) out += ";2";
    if (c.rendition & RE_ITALIC) out += ";3";
    if (c.rendition & RE_UNDERLINE) out += ";4";
    if (c.rendition & RE_BLINK) out += ";5";
    if (c.rendition & RE_REVERSE) out += ";7";
    return out + ';' + sgrColor(c.foregroundColor, true) + ';' + sgrColor(c.backgroundColor, false) + 'm';
}

QByteArray Emulation::penAsBytes(const Character &c)
{
    return sgrPen(c);
}

// The bytes that draw `screen`'s rows, from its top left, each row's trailing
// blanks of the default look left out.
static void appendScreenBytes(QByteArray &out, const Screen *screen)
{
    const int rows = screen->getLines(), columns = screen->getColumns(), history = screen->getHistLines();
    if (rows <= 0 || columns <= 0)
        return;
    const Character blank;
    QVector<Character> line(columns);
    for (int y = 0; y < rows; ++y) {
        screen->getLineStart(line.data(), columns, history + y);
        int end = columns;
        while (end > 0 && line[end - 1].character == ' ' && line[end - 1].rendition == blank.rendition
               && line[end - 1].foregroundColor == blank.foregroundColor
               && line[end - 1].backgroundColor == blank.backgroundColor)
            --end;
        if (end == 0)
            continue;
        out += "\x1b[" + QByteArray::number(y + 1) + ";1H";
        const Character *pen = nullptr;
        for (int x = 0; x < end; ++x) {
            const Character &c = line[x];
            // The right half of a double-width character, which its left
            // half's glyph already covers.
            if (c.character == 0 && x > 0 && line[x - 1].character != 0)
                continue;
            if (!pen || c.rendition != pen->rendition || c.foregroundColor != pen->foregroundColor
                || c.backgroundColor != pen->backgroundColor) {
                out += sgrPen(c);
                pen = &c;
            }
            if (c.rendition & RE_EXTENDED_CHAR) {
                ushort length = 0;
                const uint *chars = ExtendedCharTable::instance.lookupExtendedChar(c.character, length);
                out += chars && length > 0 ? QString::fromUcs4(reinterpret_cast<const char32_t *>(chars), length).toUtf8()
                                           : QByteArray(" ");
            } else if (c.character == 0) {
                out += ' ';
            } else {
                const char32_t code = static_cast<char32_t>(c.character);
                out += QString::fromUcs4(&code, 1).toUtf8();
            }
        }
        out += "\x1b[0m";
    }
}

QByteArray Emulation::screenAsBytes() const
{
    QByteArray out("\x1b[0m");
    appendScreenBytes(out, _screen[0]);
    // The primary screen's cursor goes where it is before the switch, which
    // keeps it to come back to.
    appendScreenState(out, 0);
    if (_currentScreen == _screen[1]) {
        out += "\x1b[?1049h";
        appendScreenBytes(out, _screen[1]);
        appendScreenState(out, 1);
    }
    appendSharedState(out);
    return out;
}

void Emulation::appendScreenState(QByteArray &out, int index) const
{
    out += "\x1b[" + QByteArray::number(_screen[index]->getCursorY() + 1) + ';'
        + QByteArray::number(_screen[index]->getCursorX() + 1) + 'H';
}

void Emulation::setHistory(const HistoryType& t)
{
  _screen[0]->setScroll(t);

  // setScroll() bumped the rebuilt counter (HistoryScroll backend was
  // swapped, possibly with a different capacity). Surface it so the
  // Mac-authoritative push pipeline forces a SNAPSHOT under the new
  // ring rather than emitting deltas under stale assumptions.
  notifyHistoryChangesIfAny();

  showBulk();
}

const HistoryType& Emulation::history() const
{
  return _screen[0]->getScroll();
}

void Emulation::setKeyBindings(const QString& name)
{
  _keyTranslator = KeyboardTranslatorManager::instance()->findTranslator(name);
  if (!_keyTranslator)
  {
      _keyTranslator = KeyboardTranslatorManager::instance()->defaultTranslator();
  }
}

QString Emulation::keyBindings() const
{
  return _keyTranslator->name();
}

void Emulation::receiveChar(wchar_t c)
// process application unicode input to terminal
// this is a trivial scanner
{
  c &= 0xff;
  switch (c)
  {
    case '\b'      : _currentScreen->backspace();                 break;
    case '\t'      : _currentScreen->tab();                       break;
    case '\n'      : _currentScreen->newLine();                   break;
    case '\r'      : _currentScreen->toStartOfLine();             break;
    case 0x07      : emit stateSet(NOTIFYBELL);
                     break;
    default        : _currentScreen->displayCharacter(c);         break;
  };
}

void Emulation::sendKeyEvent(QKeyEvent* ev, bool)
{
  emit stateSet(NOTIFYNORMAL);

  if (!ev->text().isEmpty())
  { // A block of text
    // Note that the text is proper unicode.
    // We should do a conversion here
    emit sendData(ev->text().toUtf8().constData(),ev->text().length());
  }
}

void Emulation::sendString(const char*,int)
{
    // default implementation does nothing
}

void Emulation::sendMouseEvent(int /*buttons*/, int /*column*/, int /*row*/, int /*eventType*/)
{
    // default implementation does nothing
}

/*
   We are doing code conversion from locale to unicode first.
TODO: Character composition from the old code.  See #96536
*/

void Emulation::receiveData(const char* text, int length)
{
    emit stateSet(NOTIFYACTIVITY);

    bufferedUpdate();

    /* XXX: the following code involves encoding & decoding of "UTF-16
     * surrogate pairs", which does not work with characters higher than
     * U+10FFFF
     * https://unicodebook.readthedocs.io/unicode_encodings.html#surrogates
     */
    QByteArray ba(text, length);
    QString str = _toUtf16(ba);
    std::wstring unicodeText = str.toStdWString();

    //send characters to terminal emulator
    for (size_t i=0;i<unicodeText.length();i++)
        receiveChar(unicodeText[i]);

    //look for z-modem indicator
    //-- someone who understands more about z-modems that I do may be able to move
    //this check into the above for loop?
    for (int i=0;i<length;i++)
    {
        if (text[i] == '\030')
        {
            if ((length-i-1 > 3) && (strncmp(text+i+1, "B00", 3) == 0))
                emit zmodemDetected();
        }
    }

    // PTY-read flush boundary: every addHistLine()/setScroll()/resizeImage
    // mutation that happened while parsing this byte chunk is now done.
    // Coalesce them into a single historyAppended() (or historyRebuilt()
    // if a non-append mutation also fired) for the Mac-authoritative push
    // pipeline. cat-style line-bursts collapse into one DELTA_APPEND
    // covering all the rows committed during this flush.
    notifyHistoryChangesIfAny();

    // Lines the primary screen still holds back go into history if nothing
    // decides them soon (setSkipRepaintedHistory()).
    armHeldHistoryTimer();
}

//OLDER VERSION
//This version of onRcvBlock was commented out because
//    a)  It decoded incoming characters one-by-one, which is slow in the current version of Qt (4.2 tech preview)
//    b)  It messed up decoding of non-ASCII characters, with the result that (for example) chinese characters
//        were not printed properly.
//
//There is something about stopping the _decoder if "we get a control code halfway a multi-byte sequence" (see below)
//which hasn't been ported into the newer function (above).  Hopefully someone who understands this better
//can find an alternative way of handling the check.


/*void Emulation::onRcvBlock(const char *s, int len)
{
  emit notifySessionState(NOTIFYACTIVITY);

  bufferedUpdate();
  for (int i = 0; i < len; i++)
  {

    QString result = _decoder->toUnicode(&s[i],1);
    int reslen = result.length();

    // If we get a control code halfway a multi-byte sequence
    // we flush the _decoder and continue with the control code.
    if ((s[i] < 32) && (s[i] > 0))
    {
       // Flush _decoder
       while(!result.length())
          result = _decoder->toUnicode(&s[i],1);
       reslen = 1;
       result.resize(reslen);
       result[0] = QChar(s[i]);
    }

    for (int j = 0; j < reslen; j++)
    {
      if (result[j].characterategory() == QChar::Mark_NonSpacing)
         _currentScreen->compose(result.mid(j,1));
      else
         onRcvChar(result[j].unicode());
    }
    if (s[i] == '\030')
    {
      if ((len-i-1 > 3) && (strncmp(s+i+1, "B00", 3) == 0))
          emit zmodemDetected();
    }
  }
}*/

void Emulation::writeToStream( TerminalCharacterDecoder* _decoder ,
                               int startLine ,
                               int endLine)
{
  _currentScreen->writeLinesToStream(_decoder,startLine,endLine);
}

void Emulation::writeToStream( TerminalCharacterDecoder* _decoder)
{
  _currentScreen->writeLinesToStream(_decoder, 0, _currentScreen->getHistLines());
}

int Emulation::lineCount() const
{
    // sum number of lines currently on _screen plus number of lines in history
    return _currentScreen->getLines() + _currentScreen->getHistLines();
}

void Emulation::currentScreenSnapshot(QVector<QString> &rows, int &cursorRow, int &cursorCol) const
{
    rows.clear();
    cursorRow = -1;
    cursorCol = -1;
    if (!_currentScreen)
        return;

    const int lines = _currentScreen->getLines();
    const int cols  = _currentScreen->getColumns();
    if (lines <= 0 || cols <= 0)
        return;

    // getImage() indexes lines GLOBALLY (history THEN the live screen); the
    // visible screen occupies [histLines, histLines + lines). Copy just that band.
    const int hist = _currentScreen->getHistLines();
    QVarLengthArray<Character> buf(lines * cols);
    _currentScreen->getImage(buf.data(), lines * cols, hist, hist + lines - 1);

    rows.reserve(lines);
    for (int y = 0; y < lines; ++y) {
        const Character *line = buf.constData() + y * cols;
        QString row;
        row.reserve(cols);
        for (int x = 0; x < cols; ++x) {
            // One QChar per CELL keeps column positions absolute (the detector's
            // rule-count / indent / continuation checks depend on it). A NUL cell
            // (blank, or the trailing half of a double-width glyph) -> space; a
            // non-BMP codepoint -> U+FFFD (never part of the ASCII box structure).
            const wchar_t ch = line[x].character;
            if (ch == 0)
                row.append(QLatin1Char(' '));
            else if (static_cast<quint32>(ch) > 0xFFFF)
                row.append(QChar(QChar::ReplacementCharacter));
            else
                row.append(QChar(static_cast<char16_t>(ch)));
        }
        rows.append(row);
    }

    cursorRow = _currentScreen->getCursorY();
    cursorCol = _currentScreen->getCursorX();
}

// A cell's text, as readableText() and styledScreen() read a row: an extended
// character whole, nothing for the second half of a wide glyph, a space for a
// cell nothing was written to.
static void appendCellText(const Character &c, bool &previousWasWide, QString &line)
{
    if (c.rendition & RE_EXTENDED_CHAR) {
        ushort length = 0;
        const uint *points = ExtendedCharTable::instance.lookupExtendedChar(c.character, length);
        if (points && length > 0) {
            line.append(QString::fromUcs4(reinterpret_cast<const char32_t *>(points), length));
            previousWasWide = konsole_wcwidth(static_cast<wchar_t>(points[0])) == 2;
            return;
        }
    }
    const wchar_t ch = c.character;
    if (ch == 0) {
        // The second half of a wide glyph is an empty cell, and so is a
        // cell nothing was ever written to; only the second one is a space.
        if (!previousWasWide)
            line.append(QLatin1Char(' '));
        previousWasWide = false;
        return;
    }
    const char32_t point = static_cast<char32_t>(ch);
    line.append(QString::fromUcs4(&point, 1));
    previousWasWide = konsole_wcwidth(ch) == 2;
}

void Emulation::readableText(int historyLines, QStringList &lines, int &screenStart,
                             int &cursorRow, int &cursorCol) const
{
    lines.clear();
    screenStart = 0;
    cursorRow = -1;
    cursorCol = -1;
    if (!_currentScreen)
        return;

    const int screenLines = _currentScreen->getLines();
    const int cols = _currentScreen->getColumns();
    if (screenLines <= 0 || cols <= 0)
        return;

    // getImage() indexes history and screen as one run of lines: history first.
    const int hist = _currentScreen->getHistLines();
    const int first = qMax(0, hist - qMax(0, historyLines));
    const int count = hist + screenLines - first;
    QVector<Character> buf(count * cols);
    _currentScreen->getImage(buf.data(), count * cols, first, hist + screenLines - 1);

    // Claude Code draws a SUGGESTED next prompt as faint text (SGR 2) in its input
    // box, starting at the cursor. Nobody typed it, and a reader would take it for
    // the person's words, so it is left out.
    //
    // The rule is deliberately narrow. Faint text is ordinary output too, and a
    // pointer-shaped prefix proves nothing: any program can print "> " and faint
    // text and send the cursor back onto it. So the rule is tied to the one shape
    // that was measured, in raw captures of Claude Code 2.1.27x, and nothing about
    // other programs is assumed. ALL of this must hold:
    //   - the cursor's row starts with U+276F (the pointer) in column 0 and U+00A0
    //     (a no-break space, not a plain one) in column 1, neither of them faint;
    //   - the cursor is in column 2, on a cell that is faint and not blank, so the
    //     faint text starts exactly at the cursor;
    //   - the row directly above is the box's rule: U+2500 in column 0, and
    //     nothing but U+2500 and blanks after it;
    //   - under the cursor's row come rows holding nothing but faint text, or none
    //     at all, and directly after them the box's closing rule. The captures held
    //     one-row suggestions only; faint-only rows inside the box are taken to be
    //     a suggestion that wrapped.
    // Then the faint cells from the cursor to the end of its row, and the faint
    // cells of the rows between it and the closing rule, become spaces. Everything
    // else keeps its faint text: after "$ ", "% " or "> ", in another program's
    // input box, under a cursor parked on a program's own faint output.
    //
    // What is still lost, by choice: the faint text of a program that draws this
    // exact shape, both rules and the no-break space included, with the cursor on
    // its first faint cell. And a Claude Code that draws its box differently has
    // its suggestion read as text again, which is the cheaper of the two mistakes.
    const int cursorLine = (hist - first) + _currentScreen->getCursorY();
    const int cursorX = _currentScreen->getCursorX();
    auto isBlank = [](const Character &c) {
        return c.character == 0 || c.character == L' ' || c.character == 0x00A0;   // no-break space too
    };
    auto isFaint = [](const Character &c) { return (c.rendition & RE_FAINT) != 0; };
    auto isRuleRow = [&](int y) {
        if (y >= count || buf.at(y * cols).character != 0x2500)
            return false;
        for (int x = 1; x < cols; ++x) {
            const Character &c = buf.at(y * cols + x);
            if (c.character != 0x2500 && !isBlank(c)) return false;
        }
        return true;
    };
    auto isFaintOnlyRow = [&](int y) {
        bool anyText = false;
        for (int x = 0; x < cols; ++x) {
            const Character &c = buf.at(y * cols + x);
            if (isBlank(c)) continue;
            if (!isFaint(c)) return false;
            anyText = true;
        }
        return anyText;
    };
    int suggestionFromLine = -1, suggestionToLine = -1;
    if (cursorLine > 0 && cursorLine < count && cursorX == 2 && cols > 2) {
        const Character &pointer = buf.at(cursorLine * cols);
        const Character &gap = buf.at(cursorLine * cols + 1);
        const Character &atCursor = buf.at(cursorLine * cols + 2);
        const bool inputRow = pointer.character == 0x276F && !isFaint(pointer) &&
                              gap.character == 0x00A0 && !isFaint(gap) &&
                              isFaint(atCursor) && !isBlank(atCursor);
        if (inputRow && isRuleRow(cursorLine - 1)) {
            int closingRule = cursorLine + 1;
            while (closingRule < count && isFaintOnlyRow(closingRule))
                ++closingRule;
            if (isRuleRow(closingRule)) {
                suggestionFromLine = cursorLine;
                suggestionToLine = closingRule - 1;
            }
        }
    }
    auto isSuggestionCell = [&](int y, int x) {
        return y >= suggestionFromLine && y <= suggestionToLine && isFaint(buf.at(y * cols + x)) &&
               (y > suggestionFromLine || x >= cursorX);
    };

    lines.reserve(count);
    for (int y = 0; y < count; ++y) {
        const Character *cell = buf.constData() + y * cols;
        QString line;
        line.reserve(cols);
        bool previousWasWide = false;
        for (int x = 0; x < cols; ++x) {
            const Character &c = cell[x];
            if (isSuggestionCell(y, x)) {
                line.append(QLatin1Char(' '));
                previousWasWide = false;
                continue;
            }
            appendCellText(c, previousWasWide, line);
        }
        int end = line.size();
        while (end > 0 && line.at(end - 1) == QLatin1Char(' '))
            --end;
        line.truncate(end);
        lines.append(line);
    }

    screenStart = hist - first;
    cursorRow = _currentScreen->getCursorY();
    cursorCol = _currentScreen->getCursorX();
}

void Emulation::styledScreen(QStringList &lines, QStringList &styles, int &cursorRow,
                             int &cursorIndex) const
{
    lines.clear();
    styles.clear();
    cursorRow = -1;
    cursorIndex = -1;
    if (!_currentScreen)
        return;
    const int screenLines = _currentScreen->getLines();
    const int cols = _currentScreen->getColumns();
    if (screenLines <= 0 || cols <= 0)
        return;
    const int hist = _currentScreen->getHistLines();
    QVector<Character> buf(screenLines * cols);
    _currentScreen->getImage(buf.data(), screenLines * cols, hist, hist + screenLines - 1);
    const int cursorY = _currentScreen->getCursorY();
    const int cursorX = _currentScreen->getCursorX();

    // Decoded as readableText() decodes a row, each QChar given its cell's style.
    lines.reserve(screenLines);
    styles.reserve(screenLines);
    for (int y = 0; y < screenLines; ++y) {
        const Character *cell = buf.constData() + y * cols;
        QString line, style;
        line.reserve(cols);
        style.reserve(cols);
        bool previousWasWide = false;
        for (int x = 0; x < cols; ++x) {
            const Character &c = cell[x];
            if (y == cursorY && x == cursorX)
                cursorIndex = line.size();
            const QChar mark(u'0' + ((c.rendition & RE_FAINT) ? 1 : 0) + ((c.rendition & RE_REVERSE) ? 2 : 0));
            appendCellText(c, previousWasWide, line);
            style.resize(line.size(), mark);
        }
        if (y == cursorY && cursorIndex < 0)
            cursorIndex = line.size();
        int end = line.size();
        while (end > 0 && line.at(end - 1) == QLatin1Char(' '))
            --end;
        line.truncate(end);
        style.truncate(end);
        lines.append(line);
        styles.append(style);
    }
    cursorRow = cursorY;
}

void Emulation::showBulk()
{
    _bulkTimer1.stop();
    _bulkTimer2.stop();

    emit outputChanged();

    _currentScreen->resetScrolledLines();
    _currentScreen->resetDroppedLines();
    _currentScreen->resetLateHistoryLines();
}

void Emulation::bufferedUpdate()
{
    static const int BULK_TIMEOUT1 = 10;
    static const int BULK_TIMEOUT2 = 40;

   _bulkTimer1.setSingleShot(true);
   _bulkTimer1.start(BULK_TIMEOUT1);
   if (!_bulkTimer2.isActive())
   {
      _bulkTimer2.setSingleShot(true);
      _bulkTimer2.start(BULK_TIMEOUT2);
   }
}

char Emulation::eraseChar() const
{
  return '\b';
}

void Emulation::setImageSize(int lines, int columns)
{
  if ((lines < 1) || (columns < 1))
    return;

  QSize screenSize[2] = { QSize(_screen[0]->getColumns(),
                                _screen[0]->getLines()),
                          QSize(_screen[1]->getColumns(),
                                _screen[1]->getLines()) };
  QSize newSize(columns,lines);

  if (newSize == screenSize[0] && newSize == screenSize[1])
    return;

  // When a TUI app is active (alternate screen), skip reflow on the
  // primary screen — the TUI redraws on SIGWINCH, and the shell redraws
  // when the user exits. Reflowing the invisible primary screen is
  // unnecessary and can cause stale size issues.
  if (_currentScreen == _screen[1])
    _screen[0]->resizeImageLegacy(lines,columns);
  else
    _screen[0]->resizeImage(lines,columns);
  _screen[1]->resizeImage(lines,columns);

  emit imageSizeChanged(lines,columns);

  // Column reflow may have rewritten primary HistoryScroll non-append
  // (resizeImage) — flush mutation observers BEFORE bufferedUpdate so the
  // Mac-authoritative push pipeline emits its SNAPSHOT before any UI tick.
  notifyHistoryChangesIfAny();

  bufferedUpdate();
}

QSize Emulation::imageSize() const
{
  return {_currentScreen->getColumns(), _currentScreen->getLines()};
}

uint ExtendedCharTable::extendedCharHash(uint* unicodePoints , ushort length) const
{
    uint hash = 0;
    for ( ushort i = 0 ; i < length ; i++ )
    {
        hash = 31*hash + unicodePoints[i];
    }
    return hash;
}
bool ExtendedCharTable::extendedCharMatch(uint hash , uint* unicodePoints , ushort length) const
{
    uint* entry = extendedCharTable[hash];

    // compare given length with stored sequence length ( given as the first ushort in the
    // stored buffer )
    if ( entry == nullptr || entry[0] != length )
       return false;
    // if the lengths match, each character must be checked.  the stored buffer starts at
    // entry[1]
    for ( int i = 0 ; i < length ; i++ )
    {
        if ( entry[i+1] != unicodePoints[i] )
           return false;
    }
    return true;
}
uint ExtendedCharTable::createExtendedChar(uint* unicodePoints , ushort length)
{
    // look for this sequence of points in the table
    uint hash = extendedCharHash(unicodePoints,length);
    const uint initialHash = hash;
    bool triedCleaningSolution = false;

    // check existing entry for match
    while (extendedCharTable.contains(hash) && hash != 0) // 0 has a special meaning for chars so we don't use it
    {
        if (extendedCharMatch(hash, unicodePoints, length))
        {
            // this sequence already has an entry in the table,
            // return its hash
            return hash;
        }
        else
        {
            // if hash is already used by another, different sequence of
            // unicode character points, then try next hash
            hash++;

            if (hash == initialHash)
            {
                if (!triedCleaningSolution)
                {
                    triedCleaningSolution = true;
                    // All the hashes are full, go to all Screens and try to free any
                    // This is slow but should happen very rarely
                    QSet<uint> usedExtendedChars;
                    for (const auto &w : std::as_const(windows))
                    {
                        if (w->screen())
                        {
                            usedExtendedChars += w->screen()->usedExtendedChars();
                        }
                    }

                    QHash<uint,uint*>::iterator it = extendedCharTable.begin();
                    QHash<uint,uint*>::iterator itEnd = extendedCharTable.end();
                    while (it != itEnd)
                    {
                        if (usedExtendedChars.contains(it.key()))
                        {
                            ++it;
                        }
                        else
                        {
                            it = extendedCharTable.erase(it);
                        }
                    }
                }
                else
                {
                    qWarning() << "Using all the extended char hashes, going to miss this extended character";
                    return 0;
                }
            }
        }
    }


     // add the new sequence to the table and
     // return that index
    uint* buffer = new uint[length+1];
    buffer[0] = length;
    for ( int i = 0 ; i < length ; i++ )
       buffer[i+1] = unicodePoints[i];

    extendedCharTable.insert(hash,buffer);

    return hash;
}

uint* ExtendedCharTable::lookupExtendedChar(uint hash , ushort& length) const
{
    // lookup index in table and if found, set the length
    // argument and return a pointer to the character sequence

    uint* buffer = extendedCharTable[hash];
    if ( buffer )
    {
        length = buffer[0];
        return buffer+1;
    }
    else
    {
        length = 0;
        return nullptr;
    }
}

ExtendedCharTable::ExtendedCharTable()
{
}
ExtendedCharTable::~ExtendedCharTable()
{
    // free all allocated character buffers
    QHashIterator<uint,uint*> iter(extendedCharTable);
    while ( iter.hasNext() )
    {
        iter.next();
        delete[] iter.value();
    }
}

// global instance
ExtendedCharTable ExtendedCharTable::instance;


//#include "Emulation.moc"
