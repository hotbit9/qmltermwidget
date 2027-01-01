/*
    Copyright (C) 2007 by Robert Knight <robertknight@gmail.com>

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
#include "ScreenWindow.h"

// Qt
#include <QtDebug>

// Konsole
#include "Screen.h"

using namespace Konsole;

// The top line that puts the screen's last line on the window's last row.
static int bottomTopLine(const Screen* screen, int windowLines)
{
    return qMax(0, screen->getHistLines() - (windowLines - screen->getLines()));
}

// Whether the cursor's line is at or below topLine. For the bottom top line
// this is false only when the screen is taller than the window and the
// cursor sits above the rows the window would show there.
static bool cursorAtOrBelow(const Screen* screen, int topLine)
{
    return screen->getHistLines() + screen->getCursorY() >= topLine;
}

ScreenWindow::ScreenWindow(QObject* parent)
    : QObject(parent)
    , _screen(nullptr)
    , _windowBuffer(nullptr)
    , _windowBufferSize(0)
    , _bufferNeedsUpdate(true)
    , _windowLines(1)
    , _currentLine(0)
    , _trackOutput(true)
    , _scrollCount(0)
{
}
ScreenWindow::~ScreenWindow()
{
    delete[] _windowBuffer;
}
void ScreenWindow::setScreen(Screen* screen)
{
    Q_ASSERT( screen );

    _screen = screen;
}

Screen* ScreenWindow::screen() const
{
    return _screen;
}

Character* ScreenWindow::getImage()
{
    // reallocate internal buffer if the window size has changed
    int size = windowLines() * windowColumns();
    if (_windowBuffer == nullptr || _windowBufferSize != size)
    {
        delete[] _windowBuffer;
        _windowBufferSize = size;
        _windowBuffer = new Character[size];
        _bufferNeedsUpdate = true;
    }

     if (!_bufferNeedsUpdate)
        return _windowBuffer;

    _screen->getImage(_windowBuffer,size,
                      currentLine(),endWindowLine());

    // this window may look beyond the end of the screen, in which
    // case there will be an unused area which needs to be filled
    // with blank characters
    fillUnusedArea();

    _bufferNeedsUpdate = false;
    return _windowBuffer;
}

void ScreenWindow::fillUnusedArea()
{
    int screenEndLine = _screen->getHistLines() + _screen->getLines() - 1;
    int windowEndLine = currentLine() + windowLines() - 1;

    int unusedLines = windowEndLine - screenEndLine;
    int charsToFill = unusedLines * windowColumns();

    Screen::fillWithDefaultChar(_windowBuffer + _windowBufferSize - charsToFill,charsToFill);
}

// return the index of the line at the end of this window, or if this window
// goes beyond the end of the screen, the index of the line at the end
// of the screen.
//
// when passing a line number to a Screen method, the line number should
// never be more than endWindowLine()
//
int ScreenWindow::endWindowLine() const
{
    return qMin(currentLine() + windowLines() - 1,
                lineCount() - 1);
}
QVector<LineProperty> ScreenWindow::getLineProperties()
{
    QVector<LineProperty> result = _screen->getLineProperties(currentLine(),endWindowLine());

    if (result.count() != windowLines())
        result.resize(windowLines());

    return result;
}

QString ScreenWindow::selectedText( bool preserveLineBreaks ) const
{
    return _screen->selectedText( preserveLineBreaks );
}

void ScreenWindow::getSelectionStart( int& column , int& line )
{
    _screen->getSelectionStart(column,line);
    line -= currentLine();
}
void ScreenWindow::getSelectionEnd( int& column , int& line )
{
    _screen->getSelectionEnd(column,line);
    line -= currentLine();
}
void ScreenWindow::setSelectionStart( int column , int line , bool columnMode )
{
    _screen->setSelectionStart( column , qMin(line + currentLine(),endWindowLine())  , columnMode);

    _bufferNeedsUpdate = true;
    emit selectionChanged();
}

void ScreenWindow::setSelectionEnd( int column , int line )
{
    _screen->setSelectionEnd( column , qMin(line + currentLine(),endWindowLine()) );

    _bufferNeedsUpdate = true;
    emit selectionChanged();
}

bool ScreenWindow::isSelected( int column , int line )
{
    return _screen->isSelected( column , qMin(line + currentLine(),endWindowLine()) );
}

void ScreenWindow::clearSelection()
{
    _screen->clearSelection();
    _bufferNeedsUpdate = true;

    emit selectionChanged();
    emit outputChanged();
}

void ScreenWindow::setWindowLines(int lines)
{
    Q_ASSERT(lines > 0);
    if (_windowLines == lines)
        return;
    _windowLines = lines;
    _bufferNeedsUpdate = true;

    // A window that follows output keeps the screen's last line in sight when
    // its height changes, without waiting for more output. A shorter window
    // moves down to the bottom, unless the screen is taller than the window
    // and the cursor sits above those bottom rows (the same exception as in
    // notifyOutputChanged()). A taller window moves back up, but not past the
    // screen's first line: rows the emulator does not have yet show as blank
    // space below instead of uncovering history above the prompt.
    if (_trackOutput && _screen) {
        const int targetLine = bottomTopLine(_screen, lines);
        if (_currentLine < targetLine && cursorAtOrBelow(_screen, targetLine))
            _currentLine = targetLine;
        else if (_currentLine > targetLine)
            _currentLine = qMax(targetLine, qMin(_currentLine, _screen->getHistLines()));
    }
}
int ScreenWindow::windowLines() const
{
    return _windowLines;
}

int ScreenWindow::windowColumns() const
{
    return _screen->getColumns();
}

int ScreenWindow::lineCount() const
{
    return _screen->getHistLines() + _screen->getLines();
}

int ScreenWindow::columnCount() const
{
    return _screen->getColumns();
}

QPoint ScreenWindow::cursorPosition() const
{
    QPoint position;

    position.setX( _screen->getCursorX() );
    position.setY( _screen->getCursorY() );

    return position;
}

int ScreenWindow::currentLine() const
{
    // Preserve the current top line when the window grows. This makes
    // vertical expansion add blank space below the viewport instead of
    // revealing older history above and pulling the prompt downward.
    return qBound(0, _currentLine, qMax(0, lineCount() - 1));
}

void ScreenWindow::scrollBy( RelativeScrollMode mode , int amount )
{
    if ( mode == ScrollLines )
    {
        scrollTo( currentLine() + amount );
    }
    else if ( mode == ScrollPages )
    {
        scrollTo( currentLine() + amount * ( windowLines() / 2 ) );
    }
}

bool ScreenWindow::atEndOfOutput() const
{
    return currentLine() >= qMax(0, lineCount() - windowLines());
}

void ScreenWindow::scrollTo( int line )
{
    int maxCurrentLineNumber = qMax(0, lineCount() - windowLines());
    line = qBound(0,line,maxCurrentLineNumber);

    const int delta = line - _currentLine;
    _currentLine = line;

    // keep track of number of lines scrolled by,
    // this can be reset by calling resetScrollCount()
    _scrollCount += delta;

    _bufferNeedsUpdate = true;

    emit scrolled(_currentLine);
}

void ScreenWindow::setTrackOutput(bool trackOutput)
{
    _trackOutput = trackOutput;
}

bool ScreenWindow::trackOutput() const
{
    return _trackOutput;
}

int ScreenWindow::scrollCount() const
{
    return _scrollCount;
}

void ScreenWindow::resetScrollCount()
{
    _scrollCount = 0;
}

QRect ScreenWindow::scrollRegion() const
{
    bool equalToScreenSize = windowLines() == _screen->getLines();

    if ( atEndOfOutput() && equalToScreenSize )
        return _screen->lastScrolledRegion();
    else
        return {0,0,windowColumns(),windowLines()};
}

void ScreenWindow::notifyOutputChanged()
{
    const int scrolledLines = _screen->scrolledLines();
    const int droppedLines = _screen->droppedLines();
    // Lines the repaint filter held back and committed later push the live
    // screen down without a scroll; the window must follow them too.
    const bool viewportMovedByOutput = scrolledLines != 0 || droppedLines != 0
                                       || _screen->lateHistoryLines() != 0;

    // move window to the bottom of the screen and update scroll count
    // if this window is currently tracking the bottom of the screen
    if ( _trackOutput )
    {
        const int targetLine = bottomTopLine(_screen, windowLines());
        if (viewportMovedByOutput)
            _scrollCount -= scrolledLines;

        // Re-pin after real scrollback movement, after a clear/reset that
        // leaves the old viewport below the new live screen, and whenever the
        // cursor is on the rows the bottom view shows. Without that last case
        // a window left above the bottom stays there: the bottom also moves
        // down without any scroll when the window gets shorter or the screen
        // gets rows at the bottom (a resize), and the last screen row (an AI
        // tool's input box, the prompt) then stays hidden while the output
        // redraws in place. Do not move a fresh, non-scrolled session downward
        // just because its bootstrap screen is taller than the first visible
        // widget while its first prompt is above those rows; that hides the
        // prompt behind blank rows.
        if (viewportMovedByOutput || _currentLine > targetLine
            || cursorAtOrBelow(_screen, targetLine))
            _currentLine = targetLine;
    }
    else
    {
        // if the history is not unlimited then it may
        // have run out of space and dropped the oldest
        // lines of output - in this case the screen
        // window's current line number will need to
        // be adjusted - otherwise the output will scroll
        _currentLine = qMax(0,_currentLine -
                              droppedLines);

        // ensure that the screen window's current position does
        // not go beyond the bottom of the screen
        _currentLine = qMin( _currentLine , _screen->getHistLines() );
    }

    _screen->restoreSelection();
    _bufferNeedsUpdate = true;

    emit outputChanged();
}

void ScreenWindow::handleCommandFromKeyboard(KeyboardTranslator::Command command)
{
    // Keyboard-based navigation
    bool update = false;

    // EraseCommand is handled in Vt102Emulation
    if ( command & KeyboardTranslator::ScrollPageUpCommand )
    {
        scrollBy( ScreenWindow::ScrollPages , -1 );
        update = true;
    }
    if ( command & KeyboardTranslator::ScrollPageDownCommand )
    {
        scrollBy( ScreenWindow::ScrollPages , 1 );
        update = true;
    }
    if ( command & KeyboardTranslator::ScrollLineUpCommand )
    {
        scrollBy( ScreenWindow::ScrollLines , -1 );
        update = true;
    }
    if ( command & KeyboardTranslator::ScrollLineDownCommand )
    {
        scrollBy( ScreenWindow::ScrollLines , 1 );
        update = true;
    }
    if ( command & KeyboardTranslator::ScrollDownToBottomCommand )
    {
        Q_EMIT scrollToEnd();
        update = true;
    }
    if ( command & KeyboardTranslator::ScrollUpToTopCommand)
    {
        scrollTo(0);
        update = true;
    }
    // TODO: KeyboardTranslator::ScrollLockCommand
    // TODO: KeyboardTranslator::SendCommand

    if ( update )
    {
        setTrackOutput( atEndOfOutput() );

        Q_EMIT outputChanged();
    }
}

//#include "ScreenWindow.moc"
