/*
    This file is part of Konsole, a terminal emulator for KDE.

    Copyright 2006-2008 by Robert Knight <robertknight@gmail.com>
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
#include "TerminalDisplay.h"

// C++
#include <cmath>
#include <QMetaMethod>
#include <cstdio>

// Qt
#include <QAbstractButton>
#include <QApplication>
#include <QGuiApplication>
#include <QQuickWindow>
// GPU text-rendering (Phase 1 scaffold + Phase 2a text): scene-graph node types
// + the marker-file flag check.
#include <QSGClipNode>
#include <QSGNode>
#include <QSGRectangleNode>
#include <QSGTextNode>
#include <QQuickWindow>
#include <QTextLayout>
#include <QTextOption>
#include <QBoxLayout>
#include <QClipboard>
#include <QKeyEvent>
#include <QEvent>
#include <QTime>
#include <QDateTime>
#include <QFile>
#include <QGridLayout>
#include <QLabel>
#include <QLayout>
#include <QMessageBox>
#include <QMimeData>
#include <QPainter>
#include <QPixmap>
#include <QRegularExpression>
#include <QStyle>
#include <QTimer>
#include <QtDebug>
#include <QUrl>
#include <QDesktopServices>
#include <QDrag>
#include <QDir>
#include <QFileInfo>
#include <QProcess>

// KDE
//#include <kshell.h>
//#include <KColorScheme>
//#include <KCursor>
//#include <kdebug.h>
//#include <KLocale>
//#include <KMenu>
//#include <KNotification>
//#include <KGlobalSettings>
//#include <KShortcut>
//#include <KIO/NetAccess>

// Konsole
//#include <config-apps.h>
#include "Filter.h"
#include "konsole_wcwidth.h"
#include "Screen.h"
#include "ScreenWindow.h"
#include "TerminalCharacterDecoder.h"

using namespace Konsole;
using namespace Qt::Literals::StringLiterals;

#ifndef loc
#define loc(X,Y) ((Y)*_columns+(X))
#endif

#define yMouseScroll 1

#define REPCHAR   "ABCDEFGHIJKLMNOPQRSTUVWXYZ" \
                  "abcdefgjijklmnopqrstuvwxyz" \
                  "0123456789./+@"

const ColorEntry Konsole::base_color_table[TABLE_COLORS] =
// The following are almost IBM standard color codes, with some slight
// gamma correction for the dim colors to compensate for bright X screens.
// It contains the 8 ansiterm/xterm colors in 2 intensities.
{
  // Fixme: could add faint colors here, also.
  // normal
  ColorEntry(QColor(0x00,0x00,0x00), false), ColorEntry( QColor(0xB2,0xB2,0xB2), true), // Dfore, Dback
  ColorEntry(QColor(0x00,0x00,0x00), false), ColorEntry( QColor(0xB2,0x18,0x18), false), // Black, Red
  ColorEntry(QColor(0x18,0xB2,0x18), false), ColorEntry( QColor(0xB2,0x68,0x18), false), // Green, Yellow
  ColorEntry(QColor(0x18,0x18,0xB2), false), ColorEntry( QColor(0xB2,0x18,0xB2), false), // Blue, Magenta
  ColorEntry(QColor(0x18,0xB2,0xB2), false), ColorEntry( QColor(0xB2,0xB2,0xB2), false), // Cyan, White
  // intensiv
  ColorEntry(QColor(0x00,0x00,0x00), false), ColorEntry( QColor(0xFF,0xFF,0xFF), true),
  ColorEntry(QColor(0x68,0x68,0x68), false), ColorEntry( QColor(0xFF,0x54,0x54), false),
  ColorEntry(QColor(0x54,0xFF,0x54), false), ColorEntry( QColor(0xFF,0xFF,0x54), false),
  ColorEntry(QColor(0x54,0x54,0xFF), false), ColorEntry( QColor(0xFF,0x54,0xFF), false),
  ColorEntry(QColor(0x54,0xFF,0xFF), false), ColorEntry( QColor(0xFF,0xFF,0xFF), false)
};

// scroll increment used when dragging selection at top/bottom of window.

// static
bool TerminalDisplay::HAVE_TRANSPARENCY = false;

// we use this to force QPainter to display text in LTR mode
// more information can be found in: http://unicode.org/reports/tr9/
const QChar LTR_OVERRIDE_CHAR( 0x202D );

/* ------------------------------------------------------------------------- */
/*                                                                           */
/*                                Colors                                     */
/*                                                                           */
/* ------------------------------------------------------------------------- */

/* Note that we use ANSI color order (bgr), while IBMPC color order is (rgb)

   Code        0       1       2       3       4       5       6       7
   ----------- ------- ------- ------- ------- ------- ------- ------- -------
   ANSI  (bgr) Black   Red     Green   Yellow  Blue    Magenta Cyan    White
   IBMPC (rgb) Black   Blue    Green   Cyan    Red     Magenta Yellow  White
*/


// using global statics for the unclutter feature makes tracking the override cursor simple
// there's only one cursor to override and only one terminal relevant for that at any time
// gs_deadSpot serves as flag and also allows a position check - it doesn't matter that this isn't
// correct when checking the position across instances as its only purpose is to catch judder when
// the user doesn't really touch the mouse - once the mouse moves we'll quickly be out of the deadzone
static QPoint gs_deadSpot(-1,-1);
static QPoint gs_futureDeadSpot;
std::shared_ptr<QTimer> TerminalDisplay::_hideMouseTimer;

ScreenWindow* TerminalDisplay::screenWindow() const
{
    return _screenWindow;
}
void TerminalDisplay::setScreenWindow(ScreenWindow* window)
{
    // disconnect existing screen window if any
    if ( _screenWindow )
    {
        disconnect( _screenWindow , nullptr , this , nullptr );
    }

    _screenWindow = window;
    _promptTagFinder.reset();

    if ( window )
    {
        connect(_screenWindow, &ScreenWindow::outputChanged, this, &TerminalDisplay::updateLineProperties);
        connect(_screenWindow, &ScreenWindow::outputChanged, this, &TerminalDisplay::updateImage);
        connect(_screenWindow, &ScreenWindow::outputChanged, this,
                [this] { _lastOutputMs = double(QDateTime::currentMSecsSinceEpoch()); });
        connect(_screenWindow, &ScreenWindow::selectionChanged, this, &TerminalDisplay::updateImage);
        connect(_screenWindow, &ScreenWindow::scrollToEnd, this, &TerminalDisplay::scrollToEnd);
        window->setWindowLines(_lines);
    }
}

const ColorEntry* TerminalDisplay::colorTable() const
{
  return _colorTable;
}
void TerminalDisplay::setBackgroundColor(const QColor& color)
{
    _colorTable[DEFAULT_BACK_COLOR].color = color;
    QPalette p = palette();
      p.setColor( backgroundRole(), color );
      setPalette( p );

      // Avoid propagating the palette change to the scroll bar
      _scrollBar->setPalette( QApplication::palette() );

    update();
    emit plainColorsChanged();
}
void TerminalDisplay::setForegroundColor(const QColor& color)
{
    _colorTable[DEFAULT_FORE_COLOR].color = color;

    update();
    emit plainColorsChanged();
}
void TerminalDisplay::setColorTable(const ColorEntry table[])
{
  for (int i = 0; i < TABLE_COLORS; i++)
      _colorTable[i] = table[i];

  setBackgroundColor(_colorTable[DEFAULT_BACK_COLOR].color);
}

/* ------------------------------------------------------------------------- */
/*                                                                           */
/*                                   Font                                    */
/*                                                                           */
/* ------------------------------------------------------------------------- */

/*
   The VT100 has 32 special graphical characters. The usual vt100 extended
   xterm fonts have these at 0x00..0x1f.

   QT's iso mapping leaves 0x00..0x7f without any changes. But the graphicals
   come in here as proper unicode characters.

   We treat non-iso10646 fonts as VT100 extended and do the required mapping
   from unicode to 0x00..0x1f. The remaining translation is then left to the
   QCodec.
*/

bool TerminalDisplay::isLineChar(Character c) const {
    return _drawLineChars && c.isLineChar();
}

bool TerminalDisplay::isLineCharString(const std::wstring& string) const {
    return string.length() > 0 && _drawLineChars && (string[0] & 0xFF80) == 0x2500;
}


// assert for i in [0..31] : vt100extended(vt100_graphics[i]) == i.

unsigned short Konsole::vt100_graphics[32] =
{ // 0/8     1/9    2/10    3/11    4/12    5/13    6/14    7/15
  0x0020, 0x25C6, 0x2592, 0x2409, 0x240c, 0x240d, 0x240a, 0x00b0,
  0x00b1, 0x2424, 0x240b, 0x2518, 0x2510, 0x250c, 0x2514, 0x253c,
  0xF800, 0xF801, 0x2500, 0xF803, 0xF804, 0x251c, 0x2524, 0x2534,
  0x252c, 0x2502, 0x2264, 0x2265, 0x03C0, 0x2260, 0x00A3, 0x00b7
};

void TerminalDisplay::fontChange(const QFont&)
{
  // m_font (and therefore every glyph advance) just changed: font, zoom or line
  // spacing. fontChange() is the single funnel for all m_font mutations
  // (setVTFont() assigns m_font then calls fontChange()), so clearing here is the
  // one and only invalidation point for the per-codepoint advance cache.
  clearAdvanceCache();

  QFontMetrics fm(font());
  _fontHeight = fm.height() + _lineSpacing;

  // waba TerminalDisplay 1.123:
  // "Base character width on widest ASCII character. This prevents too wide
  //  characters in the presence of double wide (e.g. Japanese) characters."
  // Get the width from representative normal width characters
  _fontWidth = qRound(static_cast<double>(fm.horizontalAdvance(QLatin1String(REPCHAR)))/static_cast<double>(qstrlen(REPCHAR)));


  // QFont::PreferFullHinting does nothing on macOS and can leave fractional advances that accumulate; add a small headroom.
  QFontMetricsF fmf(font());
  double maxAdvance = 0.0;
  for (unsigned int i = 0; i < qstrlen(REPCHAR); i++) {
    maxAdvance = qMax(maxAdvance, fmf.horizontalAdvance(QLatin1Char(REPCHAR[i])));
  }

  _fontWidth = std::min(_fontWidth, static_cast<int>(std::ceil(maxAdvance)));

  const double headway = std::abs(static_cast<double>(_fontWidth) - maxAdvance);

  // Headroom: nudge the integer cell width up by 1px when the true (fractional)
  // max advance sits just above the rounded width, so fractional advances do not
  // accumulate into overlap on macOS. Record the exact bump as the run-break
  // slack (_cellAdvanceSlack): charAdvance() returns the integer-truncated glyph
  // advance, so after this bump an ordinary monospace glyph measures
  // _fontWidth-1; the run-break "narrow/wide" tests must tolerate precisely this
  // 1px so ordinary cells still merge into a single run (else runs == cell count
  // and consolidation collapses — the GPU path's dominant cost). See
  // advanceIsNarrow()/advanceIsWide().
  _cellAdvanceSlack = 0;
  if (headway > 0.0001 && headway <= 0.5) {
    _fontWidth += 1;
    _cellAdvanceSlack = 1;
  }

  _fixedFont = true;

  int fw = fm.horizontalAdvance(QLatin1Char(REPCHAR[0]));
  for(unsigned int i=1; i< qstrlen(REPCHAR); i++)
  {
    if (fw != fm.horizontalAdvance(QLatin1Char(REPCHAR[i])))
    {
      _fixedFont = false;
      break;
    }
  }

  _fixedFont_original = _fixedFont;

  if (_fontWidth < 1)
    _fontWidth=1;

  // GPU text path: per-glyph absolute letter spacing that pulls each glyph's
  // NATURAL advance up to the integer cell width _fontWidth, so the GPU layout
  // tracks the monospace grid instead of drifting left ~0.6px/cell (maxAdvance is
  // the representative fractional advance computed above; _fontWidth is now final,
  // including the +1 headroom bump). Clamp ≥0: never pull a (rare) wider-than-cell
  // representative glyph in, which would overlap. See _gpuLetterSpacing in header.
  _gpuLetterSpacing = qMax(0.0, static_cast<double>(_fontWidth) - maxAdvance);

  _fontAscent = fm.ascent();

  emit changedFontMetricSignal( _fontHeight, _fontWidth );
  propagateSize();

  // We will run paint event testing procedure.
  // Although this operation will destroy the original content,
  // the content will be drawn again after the test.
  _drawTextTestFlag = true;
  update();
}

void TerminalDisplay::calDrawTextAdditionHeight(QPainter& painter)
{
    QRect test_rect, feedback_rect;
    test_rect.setRect(1, 1, _fontWidth * 4, _fontHeight);
    painter.save();
    painter.setOpacity(0);
    painter.drawText(test_rect, Qt::AlignBottom, LTR_OVERRIDE_CHAR + QLatin1String("Mq"), &feedback_rect);
    painter.restore();

    _drawTextAdditionHeight = qMax(0, (feedback_rect.height() - _fontHeight) / 2);

    _drawTextTestFlag = false;
}

void TerminalDisplay::setAntialias(bool antialias)
{
    if (_antialiasText != antialias) {
        _antialiasText = antialias;
        setVTFont(font()); // Trigger an update.
    }
}

void TerminalDisplay::setVTFont(const QFont& f)
{
  QFont font = f;

  // hint that text should be drawn without anti-aliasing.
  // depending on the user's font configuration, this may not be respected
  font.setStyleStrategy(_antialiasText ? QFont::PreferDefault : QFont::NoAntialias);

  // experimental optimization.  Konsole assumes that the terminal is using a
  // mono-spaced font, in which case kerning information should have no effect.
  // Disabling kerning saves some computation when rendering text.
  font.setKerning(false);

  // QFont::ForceIntegerMetrics has been removed.
  // Set full hinting instead to ensure the letters are aligned properly.
  font.setHintingPreference(QFont::PreferFullHinting);

  // "Draw intense colors in bold font" feature needs to use different font weights. StyleName
  // property, when set, doesn't allow weight changes. Since all properties (weight, stretch,
  // italic, etc) are stored in QFont independently, in almost all cases styleName is not needed.
  font.setStyleName(QString());

  // Check if font is not fixed pitch and print a warning
  if ( !QFontInfo(font).fixedPitch() )
  {
      qDebug() << "Using a variable-width font in the terminal.  This may cause performance degradation and display/alignment errors.";
  }

  m_font = font;
  fontChange(font);
  emit vtFontChanged();
  updatePromptTags();   // where a tag goes is in pixels
}

void TerminalDisplay::setBoldIntense(bool value)
{
    if ( _boldIntense != value ) {
        _boldIntense = value;
        emit boldIntenseChanged();
    }
}

void TerminalDisplay::setItalicEnabled(bool value)
{
    if (_italicEnabled != value) {
        _italicEnabled = value;
        emit italicEnabledChanged();
    }
}

// Per-instance retro flag (bound from QML to the profile's
// FontManager.lowResolutionFont). Flipping it on a LIVE tab changes which
// renderer this pane uses (GPU distance-field vs legacy QPainter), so we must
// force a fresh updatePaintNode() to perform the node-family swap. update()
// marks the item content dirty (QQuickPaintedItem::update(contentsRect())),
// which schedules exactly that. Cheap no-op when the value is unchanged.
// GUI-thread only (QML property write); the swap itself happens later on the
// render thread inside updatePaintNode(), where _lowResolutionFont is read.
void TerminalDisplay::setLowResolutionFont(bool value)
{
    if (_lowResolutionFont != value) {
        _lowResolutionFont = value;
        emit lowResolutionFontChanged();
        // A pan is by whole pixels of the texture (panStep()), which are others now.
        if (_panRange > 0)
            propagateSize();
        update(); // re-trigger updatePaintNode() so the renderer follows the profile
    }
}

void TerminalDisplay::setFont(const QFont &f)
{
    Q_UNUSED(f);
    // ignore font change request if not coming from konsole itself
}

/* ------------------------------------------------------------------------- */
/*                                                                           */
/*                         Constructor / Destructor                          */
/*                                                                           */
/* ------------------------------------------------------------------------- */

TerminalDisplay::TerminalDisplay(QQuickItem *parent)
:QQuickPaintedItem(parent)
,_screenWindow(nullptr)
,_allowBell(true)
,_gridLayout(nullptr)
,_fontHeight(1)
,_fontWidth(1)
,_fontAscent(1)
,_boldIntense(true)
,_italicEnabled(true)
,_lines(1)
,_columns(1)
,_usedLines(1)
,_usedColumns(1)
,_contentHeight(1)
,_contentWidth(1)
,_image(nullptr)
,_randomSeed(0)
,_resizing(false)
,_terminalSizeHint(false)
,_terminalSizeStartup(true)
,_bidiEnabled(true)
,_mouseMarks(false)
,_disabledBracketedPasteMode(false)
,_actSel(0)
,_wordSelectionMode(false)
,_lineSelectionMode(false)
,_preserveLineBreaks(false)
,_columnSelectionMode(false)
,_scrollbarLocation(QTermWidget::NoScrollBar)
,_wordCharacters(QLatin1String(":@-./_~"))
,_bellMode(SystemBeepBell)
,_blinking(false)
,_hasBlinker(false)
,_cursorBlinking(false)
,_hasBlinkingCursor(false)
,_allowBlinkingText(true)
,_ctrlDrag(false)
,_tripleClickMode(SelectWholeLine)
,_isFixedSize(false)
,_possibleTripleClick(false)
,_resizeWidget(nullptr)
,_resizeTimer(nullptr)
,_flowControlWarningEnabled(false)
,_outputSuspendedLabel(nullptr)
,_lineSpacing(0)
,_colorsInverted(false)
,_opacity(static_cast<qreal>(1))
,_backgroundMode(None)
,_filterChain(new TerminalImageFilterChain())
,_filePathFilter(nullptr)
,_cursorShape(Emulation::KeyboardCursorShape::BlockCursor)
,mMotionAfterPasting(NoMoveScreenWindow)
,_confirmMultilinePaste(false)
,m_font("Monospace", 12)
,m_color_role(QPalette::Window)
// Left unset, a display built in the memory of a destroyed one still read that
// one's session here; given a new session at the same address, setSession()
// took it for the one it had and left the display attached to nothing.
,m_session(nullptr)
,m_full_cursor_height(false)
,_leftBaseMargin(1)
,_topBaseMargin(1)
,_drawLineChars(true)
,_mouseAutohideDelay(-1)
{
  // terminal applications are not designed with Right-To-Left in mind,
  // so the layout is forced to Left-To-Right
  //setLayoutDirection(Qt::LeftToRight);

  // The offsets are not yet calculated.
  // Do not calculate these too often to be more smoothly when resizing
  // konsole in opaque mode.
  _topMargin = _topBaseMargin;
  _leftMargin = _leftBaseMargin;

  m_palette = qApp->palette();

  setVTFont(m_font);

  // create scroll bar for scrolling output up and down
  // set the scroll bar's slider to occupy the whole area of the scroll bar initially
  _scrollBar = new ScrollBar();
  // since the contrast with the terminal background may not be enough,
  // the scrollbar should be auto-filled if not transient
  if (!_scrollBar->isTransient())
    _scrollBar->setAutoFillBackground(true);
  setScroll(0,0);
    _scrollBar->setCursor( Qt::ArrowCursor );
    connect(_scrollBar, SIGNAL(valueChanged(int)), this,
                          SLOT(scrollBarPositionChanged(int)));
  // qtermwidget: we have to hide it here due the _scrollbarLocation==NoScrollBar
  // check in TerminalDisplay::setScrollBarPosition(ScrollBarPosition position)
  _scrollBar->hide();

  // add URL and file path filters to the filter chain
  auto *urlFilter = new UrlFilter();
  connect(urlFilter, &UrlFilter::activated, this, [this](const QUrl& url, bool /*fromContextMenu*/) {
      openLink(url);
  });
  _filterChain->addFilter(urlFilter);
  _filePathFilter = new FilePathFilter();
  _filterChain->addFilter(_filePathFilter);

  // setup timers for blinking cursor and text
  _blinkTimer   = new QTimer(this);
  connect(_blinkTimer, SIGNAL(timeout()), this, SLOT(blinkEvent()));
  _blinkCursorTimer   = new QTimer(this);
  connect(_blinkCursorTimer, SIGNAL(timeout()), this, SLOT(blinkCursorEvent()));

  // Debounce the clickable-hotspot filter pass: updateImage() restarts this on
  // every output flush; it fires once after output settles so a burst of N
  // flushes collapses to ONE processFilters(). Parented to this for cleanup.
  _filterUpdateTimer = new QTimer(this);
  _filterUpdateTimer->setSingleShot(true);
  _filterUpdateTimer->setInterval(120);
  connect(_filterUpdateTimer, &QTimer::timeout, this, &TerminalDisplay::processFilters);

  // Coalesce rapid scroll ticks (see _scrollRepaintTimer in the header). 0ms
  // single-shot: a burst of valueChanged() ticks collapses to one updateImage()
  // at the settled (final) scroll position. Parented to this for cleanup.
  _scrollRepaintTimer = new QTimer(this);
  _scrollRepaintTimer->setSingleShot(true);
  _scrollRepaintTimer->setInterval(0);
  connect(_scrollRepaintTimer, &QTimer::timeout, this, &TerminalDisplay::scrollRepaintTimeout);

  // Per-codepoint advance cache starts empty (sentinel -1 == not computed).
  clearAdvanceCache();

  setUsesMouse(true);
  setBracketedPasteMode(false);
  setColorTable(base_color_table);
  //setMouseTracking(true);

  setAcceptedMouseButtons(Qt::LeftButton);

  setFlags(ItemHasContents | ItemAcceptsInputMethod);

    //Setup scrollbar. Be sure it is not darw on screen.
  _scrollBar->setVisible(false);
  connect(_scrollBar, SIGNAL(valueChanged(int)), this, SIGNAL(scrollbarParamsChanged(int)));

  setUseFBORendering(true);

//  setFocusPolicy( Qt::WheelFocus );

  // enable input method support
//  setAttribute(Qt::WA_InputMethodEnabled, true);

  // this is an important optimization, it tells Qt
  // that TerminalDisplay will handle repainting its entire area.
//  setAttribute(Qt::WA_OpaquePaintEvent);

//  _gridLayout = new QGridLayout(this);
//  _gridLayout->setContentsMargins(0, 0, 0, 0);

//  new AutoScrollHandler(this);
}

TerminalDisplay::~TerminalDisplay()
{
  disconnect(_blinkTimer);
  disconnect(_blinkCursorTimer);
  if (_hideMouseTimer)
    disconnect(_hideMouseTimer.get());
  qApp->removeEventFilter( this );

  delete[] _image;

  delete _gridLayout;
  delete _outputSuspendedLabel;
  delete _filterChain;
}

/* ------------------------------------------------------------------------- */
/*                                                                           */
/*                             Display Operations                            */
/*                                                                           */
/* ------------------------------------------------------------------------- */

/**
 A table for emulating the simple (single width) unicode drawing chars.
 It represents the 250x - 257x glyphs. If it's zero, we can't use it.
 if it's not, it's encoded as follows: imagine a 5x5 grid where the points are numbered
 0 to 24 left to top, top to bottom. Each point is represented by the corresponding bit.

 Then, the pixels basically have the following interpretation:
 _|||_
 -...-
 -...-
 -...-
 _|||_

where _ = none
      | = vertical line.
      - = horizontal line.
 */


enum LineEncode
{
    TopL  = (1<<1),
    TopC  = (1<<2),
    TopR  = (1<<3),

    LeftT = (1<<5),
    Int11 = (1<<6),
    Int12 = (1<<7),
    Int13 = (1<<8),
    RightT = (1<<9),

    LeftC = (1<<10),
    Int21 = (1<<11),
    Int22 = (1<<12),
    Int23 = (1<<13),
    RightC = (1<<14),

    LeftB = (1<<15),
    Int31 = (1<<16),
    Int32 = (1<<17),
    Int33 = (1<<18),
    RightB = (1<<19),

    BotL  = (1<<21),
    BotC  = (1<<22),
    BotR  = (1<<23)
};

#include "LineFont.h"

static void drawLineChar(QPainter& paint, int x, int y, int w, int h, uint8_t code)
{
    //Calculate cell midpoints, end points.
    int cx = x + w/2;
    int cy = y + h/2;
    int ex = x + w - 1;
    int ey = y + h - 1;

    quint32 toDraw = LineChars[code];

    //Top _lines:
    if (toDraw & TopL)
        paint.drawLine(cx-1, y, cx-1, cy-2);
    if (toDraw & TopC)
        paint.drawLine(cx, y, cx, cy-2);
    if (toDraw & TopR)
        paint.drawLine(cx+1, y, cx+1, cy-2);

    //Bot _lines:
    if (toDraw & BotL)
        paint.drawLine(cx-1, cy+2, cx-1, ey);
    if (toDraw & BotC)
        paint.drawLine(cx, cy+2, cx, ey);
    if (toDraw & BotR)
        paint.drawLine(cx+1, cy+2, cx+1, ey);

    //Left _lines:
    if (toDraw & LeftT)
        paint.drawLine(x, cy-1, cx-2, cy-1);
    if (toDraw & LeftC)
        paint.drawLine(x, cy, cx-2, cy);
    if (toDraw & LeftB)
        paint.drawLine(x, cy+1, cx-2, cy+1);

    //Right _lines:
    if (toDraw & RightT)
        paint.drawLine(cx+2, cy-1, ex, cy-1);
    if (toDraw & RightC)
        paint.drawLine(cx+2, cy, ex, cy);
    if (toDraw & RightB)
        paint.drawLine(cx+2, cy+1, ex, cy+1);

    //Intersection points.
    if (toDraw & Int11)
        paint.drawPoint(cx-1, cy-1);
    if (toDraw & Int12)
        paint.drawPoint(cx, cy-1);
    if (toDraw & Int13)
        paint.drawPoint(cx+1, cy-1);

    if (toDraw & Int21)
        paint.drawPoint(cx-1, cy);
    if (toDraw & Int22)
        paint.drawPoint(cx, cy);
    if (toDraw & Int23)
        paint.drawPoint(cx+1, cy);

    if (toDraw & Int31)
        paint.drawPoint(cx-1, cy+1);
    if (toDraw & Int32)
        paint.drawPoint(cx, cy+1);
    if (toDraw & Int33)
        paint.drawPoint(cx+1, cy+1);

}

static void drawOtherChar(QPainter& paint, int x, int y, int w, int h, uchar code)
{
    //Calculate cell midpoints, end points.
    const int cx = x + w / 2;
    const int cy = y + h / 2;
    const int ex = x + w - 1;
    const int ey = y + h - 1;

    // Double dashes
    if (0x4C <= code && code <= 0x4F) {
        const int xHalfGap = qMax(w / 15, 1);
        const int yHalfGap = qMax(h / 15, 1);
        switch (code) {
        case 0x4D: // BOX DRAWINGS HEAVY DOUBLE DASH HORIZONTAL
            paint.drawLine(x, cy - 1, cx - xHalfGap - 1, cy - 1);
            paint.drawLine(x, cy + 1, cx - xHalfGap - 1, cy + 1);
            paint.drawLine(cx + xHalfGap, cy - 1, ex, cy - 1);
            paint.drawLine(cx + xHalfGap, cy + 1, ex, cy + 1);
            /* Falls through. */
        case 0x4C: // BOX DRAWINGS LIGHT DOUBLE DASH HORIZONTAL
            paint.drawLine(x, cy, cx - xHalfGap - 1, cy);
            paint.drawLine(cx + xHalfGap, cy, ex, cy);
            break;
        case 0x4F: // BOX DRAWINGS HEAVY DOUBLE DASH VERTICAL
            paint.drawLine(cx - 1, y, cx - 1, cy - yHalfGap - 1);
            paint.drawLine(cx + 1, y, cx + 1, cy - yHalfGap - 1);
            paint.drawLine(cx - 1, cy + yHalfGap, cx - 1, ey);
            paint.drawLine(cx + 1, cy + yHalfGap, cx + 1, ey);
            /* Falls through. */
        case 0x4E: // BOX DRAWINGS LIGHT DOUBLE DASH VERTICAL
            paint.drawLine(cx, y, cx, cy - yHalfGap - 1);
            paint.drawLine(cx, cy + yHalfGap, cx, ey);
            break;
        }
    }

    // Rounded corner characters
    else if (0x6D <= code && code <= 0x70) {
        const int r = w * 3 / 8;
        const int d = 2 * r;
        switch (code) {
        case 0x6D: // BOX DRAWINGS LIGHT ARC DOWN AND RIGHT
            paint.drawLine(cx, cy + r, cx, ey);
            paint.drawLine(cx + r, cy, ex, cy);
            paint.drawArc(cx, cy, d, d, 90 * 16, 90 * 16);
            break;
        case 0x6E: // BOX DRAWINGS LIGHT ARC DOWN AND LEFT
            paint.drawLine(cx, cy + r, cx, ey);
            paint.drawLine(x, cy, cx - r, cy);
            paint.drawArc(cx - d, cy, d, d, 0 * 16, 90 * 16);
            break;
        case 0x6F: // BOX DRAWINGS LIGHT ARC UP AND LEFT
            paint.drawLine(cx, y, cx, cy - r);
            paint.drawLine(x, cy, cx - r, cy);
            paint.drawArc(cx - d, cy - d, d, d, 270 * 16, 90 * 16);
            break;
        case 0x70: // BOX DRAWINGS LIGHT ARC UP AND RIGHT
            paint.drawLine(cx, y, cx, cy - r);
            paint.drawLine(cx + r, cy, ex, cy);
            paint.drawArc(cx, cy - d, d, d, 180 * 16, 90 * 16);
            break;
        }
    }

    // Diagonals
    else if (0x71 <= code && code <= 0x73) {
        switch (code) {
        case 0x71: // BOX DRAWINGS LIGHT DIAGONAL UPPER RIGHT TO LOWER LEFT
            paint.drawLine(ex, y, x, ey);
            break;
        case 0x72: // BOX DRAWINGS LIGHT DIAGONAL UPPER LEFT TO LOWER RIGHT
            paint.drawLine(x, y, ex, ey);
            break;
        case 0x73: // BOX DRAWINGS LIGHT DIAGONAL CROSS
            paint.drawLine(ex, y, x, ey);
            paint.drawLine(x, y, ex, ey);
            break;
        }
    }
}

void TerminalDisplay::drawLineCharString(    QPainter& painter, int x, int y, const std::wstring& str,
                                    const Character* attributes) const
{
        const QPen& currentPen = painter.pen();

        if ( (attributes->rendition & RE_BOLD) && _boldIntense )
        {
            QPen boldPen(currentPen);
            boldPen.setWidth(3);
            painter.setPen( boldPen );
        }

        for (size_t i=0 ; i < str.length(); i++)
        {
            uint8_t code = static_cast<uint8_t>(str[i] & 0xffU);
            if (LineChars[code])
                drawLineChar(painter, x + (_fontWidth*i), y, _fontWidth, _fontHeight, code);
            else
                drawOtherChar(painter, x + (_fontWidth * i), y, _fontWidth, _fontHeight, code);
        }

        painter.setPen( currentPen );
}

void TerminalDisplay::setKeyboardCursorShape(QTermWidget::KeyboardCursorShape shape)
{
    if (_cursorShape == shape)
        return;

    _cursorShape = shape;
    emit keyboardCursorShapeChanged();

    update();
}

int TerminalDisplay::keyboardCursorShapeInt() const {
    return static_cast<int>(_cursorShape);
}
void TerminalDisplay::setKeyboardCursorShapeInt(int shape) {
    if (shape < 0 || shape > 2)
        return;
    auto s = static_cast<Emulation::KeyboardCursorShape>(shape);
    if (_cursorShape != s) {
        _cursorShape = s;
        emit keyboardCursorShapeChanged();
        update();
    }
}
QString TerminalDisplay::cursorCharacter() const { return _cursorCharacter; }
void TerminalDisplay::setCursorCharacter(const QString &ch) {
    if (_cursorCharacter != ch) {
        _cursorCharacter = ch;
        emit cursorCharacterChanged();
        update();
    }
}
QTermWidget::KeyboardCursorShape TerminalDisplay::keyboardCursorShape() const
{
    return _cursorShape;
}
void TerminalDisplay::setKeyboardCursorColor(bool useForegroundColor, const QColor& color)
{
    if (useForegroundColor)
        _cursorColor = QColor(); // an invalid color means that
                                 // the foreground color of the
                                 // current character should
                                 // be used

    else
        _cursorColor = color;
}
QColor TerminalDisplay::keyboardCursorColor() const
{
    return _cursorColor;
}

void TerminalDisplay::setOpacity(qreal opacity)
{
    _opacity = qBound(static_cast<qreal>(0), opacity, static_cast<qreal>(1));
}

void TerminalDisplay::setBackgroundImage(const QString& backgroundImage)
{
    if (!backgroundImage.isEmpty())
    {
        _backgroundImage.load(backgroundImage);
        //setAttribute(Qt::WA_OpaquePaintEvent, false);
    }
    else
    {
        _backgroundImage = QPixmap();
        //setAttribute(Qt::WA_OpaquePaintEvent, true);
    }
}

void TerminalDisplay::setBackgroundMode(BackgroundMode mode)
{
    _backgroundMode = mode;
}

void TerminalDisplay::drawBackground(QPainter& painter, const QRect& rect, const QColor& backgroundColor, bool useOpacitySetting )
{
        // The whole widget rectangle is filled by the background color from
        // the color scheme set in setColorTable(), while the scrollbar is
        // left to the widget style for a consistent look.
        if ( useOpacitySetting )
        {
            if (_backgroundImage.isNull()) {
                QColor color(backgroundColor);
                color.setAlphaF(_opacity);

                painter.save();
                painter.setCompositionMode(QPainter::CompositionMode_Source);
                painter.fillRect(rect, color);
                painter.restore();
            }
        }
        else
            painter.fillRect(rect, backgroundColor);
}

void TerminalDisplay::drawCursor(QPainter& painter,
                                 const QRect& rect,
                                 const QColor& foregroundColor,
                                 const QColor& backgroundColor,
                                 bool& invertCharacterColor)
{
    QRect cursorRect = rect;

    cursorRect.setHeight(_fontHeight - ((m_full_cursor_height) ? 0 : _lineSpacing  - 1));

    if (!_cursorBlinking)
    {
       if ( _cursorColor.isValid() )
           painter.setPen(_cursorColor);
       else
           painter.setPen(foregroundColor);

       if ( _cursorShape == Emulation::KeyboardCursorShape::BlockCursor )
       {
            // draw the cursor outline, adjusting the area so that
            // it is draw entirely inside 'rect'
            float penWidth = qMax(1,painter.pen().width());

            //
            painter.drawRect(
                cursorRect.adjusted(
                    + penWidth/2 + fmod(penWidth, 2),
                    + penWidth/2 + fmod(penWidth, 2),
                    - penWidth/2 - fmod(penWidth, 2),
                    - penWidth/2 - fmod(penWidth, 2)
                )
            );

            //if ( hasFocus() )
            if ( true ) //QMLTermWidget: Always fill the cursor. Even when not in focus.
            {
                painter.fillRect(cursorRect, _cursorColor.isValid() ? _cursorColor : foregroundColor);

                if (!_cursorCharacter.isEmpty())
                {
                    // Draw the character at 65% of the terminal font pixel size
                    // plus a fixed 5px offset (floor of 6px), then center it
                    // within the cursor rect using a tight bounding rect.
                    QFont charFont = font();
                    int charSize = qMax(6, charFont.pixelSize() * 65 / 100) + 5;
                    charFont.setPixelSize(charSize);
                    painter.setPen(backgroundColor);
                    painter.setFont(charFont);
                    QString ch = _cursorCharacter.left(1);
                    QFontMetrics fm(charFont);
                    QRect tight = fm.tightBoundingRect(ch);
                    int x = cursorRect.center().x() - tight.width() / 2 - tight.x();
                    int y = cursorRect.center().y() - tight.height() / 2 - tight.y();
                    painter.drawText(x, y, ch);
                    invertCharacterColor = false;
                }
                else if ( !_cursorColor.isValid() )
                {
                    // invert the colour used to draw the text to ensure that the character at
                    // the cursor position is readable
                    invertCharacterColor = true;
                }
            }
       }
       else if ( _cursorShape == Emulation::KeyboardCursorShape::UnderlineCursor )
            painter.drawLine(cursorRect.left(),
                             cursorRect.bottom(),
                             cursorRect.right(),
                             cursorRect.bottom());
       else if ( _cursorShape == Emulation::KeyboardCursorShape::IBeamCursor )
            painter.drawLine(cursorRect.left(),
                             cursorRect.top(),
                             cursorRect.left(),
                             cursorRect.bottom());

    }
}

void TerminalDisplay::drawCharacters(QPainter& painter,
                                     const QRect& rect,
                                     const std::wstring& text,
                                     const Character* style,
                                     bool invertCharacterColor,
                                     bool tooWide)
{
    // don't draw text which is currently blinking
    if ( _blinking && (style->rendition & RE_BLINK) )
        return;

    // don't draw concealed characters
    if (style->rendition & RE_CONCEAL)
            return;

    // setup bold and underline
    bool useBold = ((style->rendition & RE_BOLD) && _boldIntense) || font().bold();
    const bool useUnderline = style->rendition & RE_UNDERLINE || font().underline();
    const bool useItalic = ((style->rendition & RE_ITALIC) && _italicEnabled) || font().italic();
    const bool useStrikeOut = style->rendition & RE_STRIKEOUT || font().strikeOut();
    const bool useOverline = style->rendition & RE_OVERLINE || font().overline();

    painter.setFont(font());

    // Pin glyph advances to the integer cell grid, exactly like the GPU path
    // (see the _gpuLetterSpacing use in buildGpuNodes). Since run consolidation
    // (the +1px slack fix in walkVisibleRuns) the legacy path draws LONG
    // multi-cell runs as one string; on a font with fractional natural
    // advances the glyphs inside the run fall behind the grid by
    // (_fontWidth - advance) per cell, so the drawn text detaches from the
    // grid-aligned cursor — a blank gap before the cursor that GROWS as the
    // line lengthens. The spacing pulls every glyph's advance up to
    // _fontWidth, same as the GPU compensation; 0 for integer-advance fonts.
    const qreal wantLetterSpacing = _gpuLetterSpacing > 0.0 ? _gpuLetterSpacing : 0.0;

    QFont font = painter.font();
    if (    font.bold() != useBold
         || font.underline() != useUnderline
         || font.italic() != useItalic
         || font.strikeOut() != useStrikeOut
         || font.overline() != useOverline
         || font.letterSpacing() != wantLetterSpacing) {
       font.setBold(useBold);
       font.setUnderline(useUnderline);
       font.setItalic(useItalic);
       font.setStrikeOut(useStrikeOut);
       font.setOverline(useOverline);
       font.setLetterSpacing(QFont::AbsoluteSpacing, wantLetterSpacing);
       painter.setFont(font);
    }

    // setup pen
    const CharacterColor& textColor = ( invertCharacterColor ? style->backgroundColor : style->foregroundColor );
    const QColor color = textColor.color(_colorTable);
    QPen pen = painter.pen();
    if ( pen.color() != color )
    {
        pen.setColor(color);
        painter.setPen(color);
    }

    // draw text
    if ( isLineCharString(text) )
        drawLineCharString(painter,rect.x(),rect.y(),text,style);
    else
    {
        // Force using LTR as the document layout for the terminal area, because
        // there is no use cases for RTL emulator and RTL terminal application.
        //
        // This still allows RTL characters to be rendered in the RTL way.
        painter.setLayoutDirection(Qt::LeftToRight);

        if (_bidiEnabled) {
            if (tooWide)
            {
                QRect drawRect(rect.topLeft(), rect.size());
                drawRect.setHeight(rect.height() + _drawTextAdditionHeight);
                painter.drawText(drawRect, Qt::AlignBottom, QString::fromStdWString(text));
            }
            else
            {
                painter.drawText(rect.x(), rect.y() + _fontAscent + _lineSpacing,
                                 QString::fromStdWString(text));
            }
        }
        else
        {
            QRect drawRect(rect.topLeft(), rect.size());
            drawRect.setHeight(rect.height() + _drawTextAdditionHeight);
            painter.drawText(drawRect, Qt::AlignBottom, LTR_OVERRIDE_CHAR + QString::fromStdWString(text));
        }
    }
}

void TerminalDisplay::drawTextFragment(QPainter& painter ,
                                       const QRect& rect,
                                       const std::wstring& text,
                                       const Character* style,
                                       bool tooWide)
{
    painter.save();

    // setup painter
    const QColor foregroundColor = style->foregroundColor.color(_colorTable);
    const QColor backgroundColor = style->backgroundColor.color(_colorTable);

    // draw background if different from the display's background color
    if ( backgroundColor != palette().window().color() )
        drawBackground(painter,rect,backgroundColor,
                       false /* do not use transparency */);

    // draw cursor shape if the current character is the cursor
    // this may alter the foreground and background colors
    bool invertCharacterColor = false;
    if ( style->rendition & RE_CURSOR )
        drawCursor(painter,rect,foregroundColor,backgroundColor,invertCharacterColor);

    // draw text
    drawCharacters(painter,rect,text,style,invertCharacterColor, tooWide);

    painter.restore();
}

void TerminalDisplay::setRandomSeed(uint randomSeed) { _randomSeed = randomSeed; }
uint TerminalDisplay::randomSeed() const { return _randomSeed; }

#if 0
/*!
    Set XIM Position
*/
void TerminalDisplay::setCursorPos(const int curx, const int cury)
{
    QPoint tL  = contentsRect().topLeft();
    int    tLx = tL.x();
    int    tLy = tL.y();

    int xpos, ypos;
    ypos = _topMargin + tLy + _fontHeight*(cury-1) + _fontAscent;
    xpos = _leftMargin + tLx + _fontWidth*curx;
    //setMicroFocusHint(xpos, ypos, 0, _fontHeight); //### ???
    // fprintf(stderr, "x/y = %d/%d\txpos/ypos = %d/%d\n", curx, cury, xpos, ypos);
    _cursorLine = cury;
    _cursorCol = curx;
}
#endif

// scrolls the image by 'lines', down if lines > 0 or up otherwise.
//
// the terminal emulation keeps track of the scrolling of the character
// image as it receives input, and when the view is updated, it calls scrollImage()
// with the final scroll amount.  this improves performance because scrolling the
// display is much cheaper than re-rendering all the text for the
// part of the image which has moved up or down.
// Instead only new lines have to be drawn
void TerminalDisplay::scrollImage(int lines , const QRect& screenWindowRegion)
{
    // if the flow control warning is enabled this will interfere with the
    // scrolling optimizations and cause artifacts.  the simple solution here
    // is to just disable the optimization whilst it is visible
    if ( _outputSuspendedLabel && _outputSuspendedLabel->isVisible() )
        return;

    // constrain the region to the display
    // the bottom of the region is capped to the number of lines in the display's
    // internal image - 2, so that the height of 'region' is strictly less
    // than the height of the internal image.
    QRect region = screenWindowRegion;
    region.setBottom( qMin(region.bottom(),this->_lines-2) );

    // return if there is nothing to do
    if (    lines == 0
         || _image == nullptr
         || !region.isValid()
         || (region.top() + abs(lines)) >= region.bottom()
         || this->_lines <= region.height() ) return;

    // hide terminal size label to prevent it being scrolled
    if (_resizeWidget && _resizeWidget->isVisible())
        _resizeWidget->hide();

    // Note:  With Qt 4.4 the left edge of the scrolled area must be at 0
    // to get the correct (newly exposed) part of the widget repainted.
    //
    // The right edge must be before the left edge of the scroll bar to
    // avoid triggering a repaint of the entire widget, the distance is
    // given by SCROLLBAR_CONTENT_GAP
    //
    // Set the QT_FLUSH_PAINT environment variable to '1' before starting the
    // application to monitor repainting.
    //
    int scrollBarWidth = _scrollBar->isHidden() ? 0 :
                         _scrollBar->isTransient() ?
                         0 : _scrollBar->width();
    const int SCROLLBAR_CONTENT_GAP = scrollBarWidth == 0 ? 0 : 1;
    QRect scrollRect;
    if ( _scrollbarLocation == QTermWidget::ScrollBarLeft )
    {
        scrollRect.setLeft(scrollBarWidth+SCROLLBAR_CONTENT_GAP);
        scrollRect.setRight(width());
    }
    else
    {
        scrollRect.setLeft(0);
        scrollRect.setRight(width() - scrollBarWidth - SCROLLBAR_CONTENT_GAP);
    }
    void* firstCharPos = &_image[ region.top() * this->_columns ];
    void* lastCharPos = &_image[ (region.top() + abs(lines)) * this->_columns ];

    int top = _topMargin + (region.top() * _fontHeight);
    int linesToMove = region.height() - abs(lines);
    int bytesToMove = linesToMove *
                      this->_columns *
                      sizeof(Character);

    Q_ASSERT( linesToMove > 0 );
    Q_ASSERT( bytesToMove > 0 );

    //scroll internal image
    if ( lines > 0 )
    {
        // check that the memory areas that we are going to move are valid
        Q_ASSERT( (char*)lastCharPos + bytesToMove <
                  (char*)(_image + (this->_lines * this->_columns)) );

        Q_ASSERT( (lines*this->_columns) < _imageSize );

        //scroll internal image down
        memmove( firstCharPos , lastCharPos , bytesToMove );

        //set region of display to scroll
        scrollRect.setTop(top);
    }
    else
    {
        // check that the memory areas that we are going to move are valid
        Q_ASSERT( (char*)firstCharPos + bytesToMove <
                  (char*)(_image + (this->_lines * this->_columns)) );

        //scroll internal image up
        memmove( lastCharPos , firstCharPos , bytesToMove );

        //set region of the display to scroll
        scrollRect.setTop(top + abs(lines) * _fontHeight);
    }
    scrollRect.setHeight(linesToMove * _fontHeight );

    Q_ASSERT(scrollRect.isValid() && !scrollRect.isEmpty());

    //scroll the display vertically to match internal _image
    //scroll( 0 , _fontHeight * (-lines) , scrollRect );
}

QRegion TerminalDisplay::hotSpotRegion() const
{
    QRegion region;
    const auto hotSpots = _filterChain->hotSpots();
    for( Filter::HotSpot* const hotSpot : hotSpots )
    {
        QRect r;
        if (hotSpot->startLine()==hotSpot->endLine()) {
            r.setLeft(hotSpot->startColumn());
            r.setTop(hotSpot->startLine());
            r.setRight(hotSpot->endColumn());
            r.setBottom(hotSpot->endLine());
            region |= imageToWidget(r);;
        } else {
            r.setLeft(hotSpot->startColumn());
            r.setTop(hotSpot->startLine());
            r.setRight(_columns);
            r.setBottom(hotSpot->startLine());
            region |= imageToWidget(r);;
            for ( int line = hotSpot->startLine()+1 ; line < hotSpot->endLine() ; line++ ) {
                r.setLeft(0);
                r.setTop(line);
                r.setRight(_columns);
                r.setBottom(line);
                region |= imageToWidget(r);;
            }
            r.setLeft(0);
            r.setTop(hotSpot->endLine());
            r.setRight(hotSpot->endColumn());
            r.setBottom(hotSpot->endLine());
            region |= imageToWidget(r);;
        }
    }
    return region;
}

void TerminalDisplay::processFilters()
{
    if (!_screenWindow)
        return;

    QRegion preUpdateHotSpots = hotSpotRegion();

    // use _screenWindow->getImage() here rather than _image because
    // other classes may call processFilters() when this display's
    // ScreenWindow emits a scrolled() signal - which will happen before
    // updateImage() is called on the display and therefore _image is
    // out of date at this point
    _filterChain->setImage( _screenWindow->getImage(),
                            _screenWindow->windowLines(),
                            _screenWindow->windowColumns(),
                            _screenWindow->getLineProperties() );
    _filterChain->process();

    QRegion postUpdateHotSpots = hotSpotRegion();

    update( preUpdateHotSpots | postUpdateHotSpots );
}

void TerminalDisplay::flushPendingFilters()
{
    // If updateImage() scheduled a debounced filter pass that hasn't run yet,
    // run it synchronously now so the caller reads fresh hotspots. Cheap no-op
    // when nothing is pending.
    if (_filterUpdateTimer && _filterUpdateTimer->isActive()) {
        _filterUpdateTimer->stop();
        processFilters();
    }
}

void TerminalDisplay::updateImage()
{
  if ( !_screenWindow )
      return;

  // TODO QMLTermWidget at the moment I'm disabling this.
  // Since this can't be scrolled we need to determine if this
  // is useful or not.

  // optimization - scroll the existing image where possible and 
  // avoid expensive text drawing for parts of the image that 
  // can simply be moved up or down
//  scrollImage( _screenWindow->scrollCount() ,
//               _screenWindow->scrollRegion() );
//  _screenWindow->resetScrollCount();

  if (!_image) {
     // Create _image.
     // The emitted changedContentSizeSignal also leads to getImage being recreated, so do this first.
     updateImageSize();
  }

  Character* const newimg = _screenWindow->getImage();
  int lines = _screenWindow->windowLines();
  int columns = _screenWindow->windowColumns();

  setScroll( _screenWindow->currentLine() , _screenWindow->lineCount() );

  Q_ASSERT( this->_usedLines <= this->_lines );
  Q_ASSERT( this->_usedColumns <= this->_columns );

  int y,x,len;

  QPoint tL  = contentsRect().topLeft();
  int    tLx = tL.x();
  int    tLy = tL.y();
  _hasBlinker = false;

  CharacterColor cf;       // undefined
  CharacterColor _clipboard;       // undefined
  int cr  = -1;   // undefined

  const int linesToUpdate = qMin(this->_lines, qMax(0,lines  ));
  const int columnsToUpdate = qMin(this->_columns,qMax(0,columns));

  wchar_t *disstrU = new wchar_t[columnsToUpdate];
  char *dirtyMask = new char[columnsToUpdate+2];
  QRegion dirtyRegion;

  // Per-cell advances come from charAdvance() (per-codepoint cache, invalidated
  // in fontChange()), so no per-update QFontMetrics is needed here. The per-line
  // _fixedFont toggle below only swaps the PAINTER font; cached advances stay
  // correct across all lines because m_font is invariant for the whole update.
  for (y = 0; y < linesToUpdate; ++y)
  {
    const Character*       currentLine = &_image[y*this->_columns];
    const Character* const newLine = &newimg[y*columns];

    bool updateLine = false;

    // The dirty mask indicates which characters need repainting. We also
    // mark surrounding neighbours dirty, in case the character exceeds
    // its cell boundaries
    memset(dirtyMask, 0, columnsToUpdate+2);

    for( x = 0 ; x < columnsToUpdate ; ++x)
    {
        if ( newLine[x] != currentLine[x] )
        {
            dirtyMask[x] = true;
        }
    }

    if (!_resizing) // not while _resizing, we're expecting a paintEvent
    for (x = 0; x < columnsToUpdate; ++x)
    {
      if ((newLine[x].rendition & RE_BLINK) != 0) {
        _hasBlinker = true;
      }

      // Start drawing if this character or the next one differs.
      // We also take the next one into account to handle the situation
      // where characters exceed their cell width.
      if (dirtyMask[x])
      {
        wchar_t c = newLine[x+0].character;
        if ( !c )
            continue;
        int p = 0;
        disstrU[p++] = c; //fontMap(c);
        bool lineDraw = isLineChar(newLine[x+0]);
        bool doubleWidth = (x+1 == columnsToUpdate) ? false : (newLine[x+1].character == 0);
        int charWidth = charAdvance(c);
        // Slack-tolerant run-break width gates (see advanceIsNarrow/advanceIsWide
        // and fontChange()'s _cellAdvanceSlack): tolerate the 1px integer-rounding
        // headroom so ordinary monospace cells coalesce into one run instead of
        // breaking per-cell.
        bool bigWidth = _fixedFont && !doubleWidth && advanceIsWide(charWidth);
        bool smallWidth = _fixedFont && advanceIsNarrow(charWidth);
        cr = newLine[x].rendition;
        _clipboard = newLine[x].backgroundColor;
        if (newLine[x].foregroundColor != cf) cf = newLine[x].foregroundColor;
        int lln = columnsToUpdate - x;
        for (len = 1; len < lln; ++len)
        {
            const Character& ch = newLine[x+len];

            if (!ch.character)
                continue; // Skip trailing part of multi-col chars.

            bool nextIsDoubleWidth = (x+len+1 == columnsToUpdate) ? false : (newLine[x+len+1].character == 0);
            int nxtCharWidth = charAdvance(newLine[x+len].character);
            bool nextIsbigWidth = _fixedFont && !nextIsDoubleWidth && advanceIsWide(nxtCharWidth);
            bool nextIsSmallWidth = _fixedFont && newLine[x+len].character && advanceIsNarrow(nxtCharWidth);

            if (ch.foregroundColor != cf ||
                ch.backgroundColor != _clipboard ||
                ch.rendition != cr ||
                !dirtyMask[x+len] ||
                isLineChar(ch) != lineDraw ||
                nextIsDoubleWidth != doubleWidth ||
                bigWidth || nextIsbigWidth ||
                smallWidth || nextIsSmallWidth)
            {
                break;
            }

          disstrU[p++] = c; //fontMap(c);
        }

        std::wstring unistr(disstrU, p);

        bool saveFixedFont = _fixedFont;
        if (lineDraw)
           _fixedFont = false;
        if (doubleWidth)
           _fixedFont = false;

        updateLine = true;

        _fixedFont = saveFixedFont;
        x += len - 1;
      }

    }

    //both the top and bottom halves of double height _lines must always be redrawn
    //although both top and bottom halves contain the same characters, only
    //the top one is actually
    //drawn.
    if (_lineProperties.count() > y) {
        if ((_lineProperties[y] & LINE_DOUBLEHEIGHT) != 0) {
            updateLine = true;
        }
    }

    // if the characters on the line are different in the old and the new _image
    // then this line must be repainted.
    if (updateLine)
    {
        // add the area occupied by this line to the region which needs to be
        // repainted
        QRect dirtyRect = QRect( _leftMargin+tLx ,
                                 _topMargin+tLy+_fontHeight*y ,
                                 _fontWidth * columnsToUpdate ,
                                 _fontHeight );

        dirtyRegion |= dirtyRect;
    }

    // replace the line of characters in the old _image with the
    // current line of the new _image
    memcpy((void*)currentLine,(const void*)newLine,columnsToUpdate*sizeof(Character));
  }

  // if the new _image is smaller than the previous _image, then ensure that the area
  // outside the new _image is cleared
  if ( linesToUpdate < _usedLines )
  {
    dirtyRegion |= QRect(   _leftMargin+tLx ,
                            _topMargin+tLy+_fontHeight*linesToUpdate ,
                            _fontWidth * this->_columns ,
                            _fontHeight * (_usedLines-linesToUpdate) );
  }
  _usedLines = linesToUpdate;

  if ( columnsToUpdate < _usedColumns )
  {
    dirtyRegion |= QRect(   _leftMargin+tLx+columnsToUpdate*_fontWidth ,
                            _topMargin+tLy ,
                            _fontWidth * (_usedColumns-columnsToUpdate) ,
                            _fontHeight * this->_lines );
  }
  _usedColumns = columnsToUpdate;

  dirtyRegion |= _inputMethodData.previousPreeditRect;

  // update the parts of the display which have changed
  update(dirtyRegion);

  if ( _hasBlinker && !_blinkTimer->isActive()) _blinkTimer->start( TEXT_BLINK_DELAY );
  if (!_hasBlinker && _blinkTimer->isActive()) { _blinkTimer->stop(); _blinking = false; }
  delete[] dirtyMask;
  delete[] disstrU;

  // Debounce the filter pass: a burst of output flushes restarts the timer so
  // the expensive whole-screen PlainTextDecode + 2 regex passes runs ONCE after
  // output settles. Any code path that consumes hotspots forces an early
  // synchronous pass via flushPendingFilters(), so this never leaves a click /
  // hover stale.
  _filterUpdateTimer->start();

  if (_followTyping)
    followTypingOutput();

  // Not debounced like the filters: a tag must move with its prompt in the
  // frame the prompt moves in. Cheap enough for that -- nothing at all without
  // a device's prompt in the session, else the screen's lines and only the
  // history lines no earlier call read.
  updatePromptTags();
}

void TerminalDisplay::showResizeNotification()
{
    // Disabled for QMLTermWidget: QWidget-based resize notification is not applicable.
}

void TerminalDisplay::setBlinkingCursor(bool blink)
{
  if (_hasBlinkingCursor != blink)
      emit blinkingCursorStateChanged();
      
  _hasBlinkingCursor=blink;

  if (blink && !_blinkCursorTimer->isActive() && hasFocus())
  {
      // QApplication::cursorFlashTime() may be negative, and a too fast
      // blinking is not good. Also, see TerminalDisplay::keyPressEvent.
      _blinkCursorTimer->start(std::max(QApplication::cursorFlashTime(), 1000) / 2);
  }

  if (!blink && _blinkCursorTimer->isActive())
  {
    _blinkCursorTimer->stop();
    if (_cursorBlinking)
      blinkCursorEvent();
    else
      _cursorBlinking = false;
  }
}

void TerminalDisplay::setBlinkingTextEnabled(bool blink)
{
    _allowBlinkingText = blink;

    if (blink && !_blinkTimer->isActive() && hasFocus())
        _blinkTimer->start(TEXT_BLINK_DELAY);

    if (!blink && _blinkTimer->isActive())
    {
        _blinkTimer->stop();
        _blinking = false;
    }
}

void TerminalDisplay::focusOutEvent(QFocusEvent*)
{
    // trigger a repaint of the cursor so that it is both visible (in case
    // it was hidden during blinking)
    // and drawn in a focused out state
    _cursorBlinking = false;
    updateCursor();
    _blinkCursorTimer->stop();

    if (_blinking)
        blinkEvent();

    _blinkTimer->stop();

    // This signal should be emitted only in the end
    // because the focus may change in response to it.
    emit termLostFocus();
}
void TerminalDisplay::focusInEvent(QFocusEvent*)
{
    if (_hasBlinkingCursor)
    {
        // see TerminalDisplay::setBlinkingCursor
        _blinkCursorTimer->start(std::max(QApplication::cursorFlashTime(), 1000) / 2);
    }
    updateCursor();

    if (_hasBlinker)
        _blinkTimer->start(TEXT_BLINK_DELAY);

    // This signal should be emitted only in the end
    // because the focus may change in response to it.
    emit termGetFocus();
}

// void TerminalDisplay::enterEvent(QEnterEvent* event)
// {
//   if (gs_deadSpot.x() < 0 && _hideMouseTimer
//       // NOTE: scrollBar->underMouse() doesn't work here
//       && !_scrollBar->rect().contains(_scrollBar->mapFromParent(event->position().toPoint())))
//   {
//     gs_futureDeadSpot = event->position().toPoint();
//     _hideMouseTimer->start(_mouseAutohideDelay);
//   }
// }

// void TerminalDisplay::leaveEvent(QEvent* event)
// {
//   if (gs_deadSpot.x() > -1)
//   {
//     gs_deadSpot = QPoint(-1,-1);
//     QApplication::restoreOverrideCursor();
//   }
// }

// QMLTermWidget version. See the upstream commented version for reference.
void TerminalDisplay::paint(QPainter *painter)
{
    QRect cr = contentsRect();

    if ( !_backgroundImage.isNull() )
    {
        QColor background = _colorTable[DEFAULT_BACK_COLOR].color;
        if (_opacity < static_cast<qreal>(1))
        {
            background.setAlphaF(_opacity);
            painter->save();
            painter->setCompositionMode(QPainter::CompositionMode_Source);
            painter->fillRect(cr, background);
            painter->restore();
        }
        else
        {
            painter->fillRect(cr, background);
        }

        painter->save();
        painter->setRenderHints(QPainter::Antialiasing | QPainter::SmoothPixmapTransform);

    if (_backgroundMode == BackgroundMode::Stretch)
    { // scale the image without keeping its proportions to fill the screen
        painter->drawPixmap(QRect(QPoint(0, 0), cr.size()), _backgroundImage);
    }
    else if (_backgroundMode == BackgroundMode::Zoom)
    { // zoom in/out the image to fit it
        QRect r = _backgroundImage.rect();
        qreal wRatio = static_cast<qreal>(cr.width()) / r.width();
        qreal hRatio = static_cast<qreal>(cr.height()) / r.height();
            if (wRatio > hRatio)
            {
                r.setWidth(qRound(r.width() * hRatio));
                r.setHeight(cr.height());
            }
            else
            {
                r.setHeight(qRound(r.height() * wRatio));
                r.setWidth(cr.width());
            }
            r.moveCenter(cr.center());
            painter->drawPixmap(r, _backgroundImage, _backgroundImage.rect());
        }
    else if (_backgroundMode == BackgroundMode::Fit)
    { // if the image is bigger than the terminal, zoom it out to fit it
        QRect r = _backgroundImage.rect();
        qreal wRatio = static_cast<qreal>(cr.width()) / r.width();
        qreal hRatio = static_cast<qreal>(cr.height()) / r.height();
            if (r.width() > cr.width())
            {
                if (wRatio <= hRatio)
                {
                    r.setHeight(qRound(r.height() * wRatio));
                    r.setWidth(cr.width());
                }
                else
                {
                    r.setWidth(qRound(r.width() * hRatio));
                    r.setHeight(cr.height());
                }
            }
            else if (r.height() > cr.height())
            {
                r.setWidth(qRound(r.width() * hRatio));
                r.setHeight(cr.height());
            }
            r.moveCenter(cr.center());
            painter->drawPixmap(r, _backgroundImage, _backgroundImage.rect());
        }
    else if (_backgroundMode == BackgroundMode::Center)
    { // center the image without scaling/zooming
        QRect r = _backgroundImage.rect();
        r.moveCenter(cr.center());
        painter->drawPixmap(r.topLeft(), _backgroundImage);
    }
        else //if (_backgroundMode == None)
        {
            painter->drawPixmap(0, 0, _backgroundImage);
        }

        painter->restore();
    }

    if(_drawTextTestFlag)
    {
        calDrawTextAdditionHeight(*painter);
    }

    QRegion regToDraw = painter->clipRegion();
    if (regToDraw.isEmpty())
        regToDraw = QRegion(cr);
    else
        regToDraw &= cr;

    for (auto rect = regToDraw.begin(); rect != regToDraw.end(); rect++)
    {
        drawBackground(*painter,*rect,palette().window().color(),
                       true /* use opacity setting */);
        QRect textRect = *rect;
        if (_panRange > 0) {
            // Whole lines, for the painter to cut: runs that started at the
            // edge of the view would be others at every pan, and the same
            // text would be drawn a little differently as it moves.
            textRect.setLeft(_leftMargin);
            textRect.setWidth(_columns * _fontWidth);
        }
        drawContents(*painter, textRect);
    }
    drawInputMethodPreeditString(*painter,preeditRect());
    paintFilters(*painter);

    // Emit after paint completes so ShaderEffectSource/burn-in captures
    // the freshly rendered FBO, not stale pre-paint content.
    emit imagePainted();
}

// qtermwidget upstream version, might be useful for reference.
//void TerminalDisplay::paintEvent( QPaintEvent* pe )
//{
//  QPainter paint(this);
//  QRect cr = contentsRect();

//  if ( !_backgroundImage.isNull() )
//  {
//    QColor background = _colorTable[DEFAULT_BACK_COLOR].color;
//    if (_opacity < static_cast<qreal>(1))
//    {
//        background.setAlphaF(_opacity);
//        paint.save();
//        paint.setCompositionMode(QPainter::CompositionMode_Source);
//        paint.fillRect(cr, background);
//        paint.restore();
//    }
//    else
//    {
//        paint.fillRect(cr, background);
//    }

//    paint.save();
//    paint.setRenderHints(QPainter::Antialiasing | QPainter::SmoothPixmapTransform);

//    if (_backgroundMode == Stretch)
//    { // scale the image without keeping its proportions to fill the screen
//        paint.drawPixmap(cr, _backgroundImage, _backgroundImage.rect());
//    }
//    else if (_backgroundMode == Zoom)
//    { // zoom in/out the image to fit it
//        QRect r = _backgroundImage.rect();
//        qreal wRatio = static_cast<qreal>(cr.width()) / r.width();
//        qreal hRatio = static_cast<qreal>(cr.height()) / r.height();
//        if (wRatio > hRatio)
//        {
//            r.setWidth(qRound(r.width() * hRatio));
//            r.setHeight(cr.height());
//        }
//        else
//        {
//            r.setHeight(qRound(r.height() * wRatio));
//            r.setWidth(cr.width());
//        }
//        r.moveCenter(cr.center());
//        paint.drawPixmap(r, _backgroundImage, _backgroundImage.rect());
//    }
//    else if (_backgroundMode == Fit)
//    { // if the image is bigger than the terminal, zoom it out to fit it
//        QRect r = _backgroundImage.rect();
//        qreal wRatio = static_cast<qreal>(cr.width()) / r.width();
//        qreal hRatio = static_cast<qreal>(cr.height()) / r.height();
//        if (r.width() > cr.width())
//        {
//            if (wRatio <= hRatio)
//            {
//                r.setHeight(qRound(r.height() * wRatio));
//                r.setWidth(cr.width());
//            }
//            else
//            {
//                r.setWidth(qRound(r.width() * hRatio));
//                r.setHeight(cr.height());
//            }
//        }
//        else if (r.height() > cr.height())
//        {
//            r.setWidth(qRound(r.width() * hRatio));
//            r.setHeight(cr.height());
//        }
//        r.moveCenter(cr.center());
//        paint.drawPixmap(r, _backgroundImage, _backgroundImage.rect());
//    }
//    else if (_backgroundMode == Center)
//    { // center the image without scaling/zooming
//        QRect r = _backgroundImage.rect();
//        r.moveCenter(cr.center());
//        paint.drawPixmap(r.topLeft(), _backgroundImage);
//    }
//    else //if (_backgroundMode == None)
//    {
//        paint.drawPixmap(0, 0, _backgroundImage);
//    }

//    paint.restore();
//  }

//  if(_drawTextTestFlag)
//  {
//    calDrawTextAdditionHeight(paint);
//  }

//  const auto rects = (pe->region() & cr).rects();
//  for (const QRect &rect : rects)
//  {
//    drawBackground(paint,rect,palette().background().color(),
//                   true /* use opacity setting */);
//    drawContents(paint, rect);
//  }
//  drawInputMethodPreeditString(paint,preeditRect());
//  paintFilters(paint);

QPoint TerminalDisplay::cursorPosition() const
{
    if (_screenWindow)
        return _screenWindow->cursorPosition();
    else
        return {0,0};
}

QPoint TerminalDisplay::cursorCell() const
{
  // Screen::getImage() marks the cursor (RE_CURSOR) on its screen row plus the
  // number of history lines the window shows above the screen, while
  // cursorPosition() is in screen coordinates. The two differ whenever the
  // window is not at the bottom (scrolled back, or following output one line
  // short of it), so anything placed at the cursor (the blink repaint, the input
  // method's composition text and cursor rectangle) uses the marked cell. The
  // screen cell is checked first (the usual case); when _image holds no cursor
  // (hidden, or outside the window), the screen cell is returned as before.
  const QPoint screenCell = cursorPosition();
  if (!_image)
    return screenCell;

  if (screenCell.x() >= 0 && screenCell.x() < _usedColumns
      && screenCell.y() >= 0 && screenCell.y() < _usedLines
      && (_image[loc(screenCell.x(),screenCell.y())].rendition & RE_CURSOR))
    return screenCell;

  for (int y = 0; y < _usedLines; y++)
  {
    for (int x = 0; x < _usedColumns; x++)
    {
      if (_image[loc(x,y)].rendition & RE_CURSOR)
        return QPoint(x, y);
    }
  }
  return screenCell;
}

QRect TerminalDisplay::preeditRect() const
{
    const int preeditLength = string_width(_inputMethodData.preeditString);

    if ( preeditLength == 0 )
        return {};

    // At the cell the cursor is drawn in, not its screen cell, so the
    // composition covers the cursor also when the window is not at the bottom.
    const QPoint cell = cursorCell();
    return QRect(_leftMargin + _fontWidth*cell.x(),
                 _topMargin + _fontHeight*cell.y(),
                 _fontWidth*preeditLength,
                 _fontHeight);
}

void TerminalDisplay::drawInputMethodPreeditString(QPainter& painter , const QRect& rect)
{
    if ( _inputMethodData.preeditString.empty() )
        return;

    const QPoint cursorPos = cursorCell();

    bool invertColors = false;
    const QColor background = _colorTable[DEFAULT_BACK_COLOR].color;
    const QColor foreground = _colorTable[DEFAULT_FORE_COLOR].color;
    // The composition takes the attributes of the cell it covers. The screen
    // cell cursorCell() falls back to is not sure to lie inside the image, so
    // outside it the default attributes are used.
    static const Character defaultStyle;
    const bool inImage = _image
                         && cursorPos.x() >= 0 && cursorPos.x() < _usedColumns
                         && cursorPos.y() >= 0 && cursorPos.y() < _usedLines;
    const Character* style = inImage ? &_image[loc(cursorPos.x(),cursorPos.y())] : &defaultStyle;

    drawBackground(painter,rect,background,true);
    drawCursor(painter,rect,foreground,background,invertColors);
    drawCharacters(painter,rect,_inputMethodData.preeditString,style,invertColors);

    _inputMethodData.previousPreeditRect = rect;
}

FilterChain* TerminalDisplay::filterChain() const
{
    return _filterChain;
}

void TerminalDisplay::paintFilters(QPainter& painter)
{
    // get color of character under mouse and use it to draw
    // lines for filters
    QPoint cursorPos = mapFromScene(QCursor::pos()).toPoint();
    int cursorLine;
    int cursorColumn;
    const int leftMargin = _leftMargin;

    getCharacterPosition( cursorPos , cursorLine , cursorColumn );
    Character cursorCharacter = _image[loc(cursorColumn,cursorLine)];

    painter.setPen( QPen(cursorCharacter.foregroundColor.color(colorTable())) );

    // iterate over hotspots identified by the display's currently active filters
    // and draw appropriate visuals to indicate the presence of the hotspot

    QList<Filter::HotSpot*> spots = _filterChain->hotSpots();
    QListIterator<Filter::HotSpot*> iter(spots);
    while (iter.hasNext())
    {
        Filter::HotSpot* spot = iter.next();

        for ( int line = spot->startLine() ; line <= spot->endLine() ; line++ )
        {
            int startColumn = 0;
            int endColumn = _columns-1; // TODO use number of _columns which are actually
                                        // occupied on this line rather than the width of the
                                        // display in _columns

            // ignore whitespace at the end of the lines
            while ( QChar(_image[loc(endColumn,line)].character).isSpace() && endColumn > 0 )
                endColumn--;

            // increment here because the column which we want to set 'endColumn' to
            // is the first whitespace character at the end of the line
            endColumn++;

            if ( line == spot->startLine() )
                startColumn = spot->startColumn();
            if ( line == spot->endLine() )
                endColumn = spot->endColumn();

            // subtract one pixel from
            // the right and bottom so that
            // we do not overdraw adjacent
            // hotspots
            //
            // subtracting one pixel from all sides also prevents an edge case where
            // moving the mouse outside a link could still leave it underlined
            // because the check below for the position of the cursor
            // finds it on the border of the target area
            QRect r;
            r.setCoords( startColumn*_fontWidth + 1 + leftMargin,
                         line*_fontHeight + 1 + _topBaseMargin,
                         endColumn*_fontWidth - 1 + leftMargin,
                         (line+1)*_fontHeight - 1 + _topBaseMargin );
            // Marker hotspots simply have a transparent rectanglular shape
            // drawn on top of them
            if ( spot->type() == Filter::HotSpot::Marker )
            {
            //TODO - Do not use a hardcoded colour for this
                painter.fillRect(r,QBrush(QColor(255,0,0,120)));
            }
        }
    }

    // Draw underline for hovered hotspots (both regex and smart-resolved)
    // Uses per-line grid coordinates to avoid QRegion rect-merging artifacts
    if (_modifierHighlight && !_mouseOverHotspotArea.isEmpty()) {
        QFontMetrics metrics(font());
        for (int line = _hoverStartLine; line <= _hoverEndLine; line++) {
            const auto runs = hoverRunsOnLine(line);
            for (const auto &[startCol, endCol] : runs) {
                if (endCol <= startCol)
                    continue;
                QRect r;
                r.setCoords(startCol*_fontWidth + 1 + leftMargin,
                            line*_fontHeight + 1 + _topBaseMargin,
                            endCol*_fontWidth - 1 + leftMargin,
                            (line+1)*_fontHeight - 1 + _topBaseMargin);
                int baseline = r.bottom() - metrics.descent();
                int underlinePos = baseline + metrics.underlinePos();
                painter.drawLine(r.left(), underlinePos, r.right(), underlinePos);
            }
        }
    }
}

// NOTE: This should be called only when "_fixedFont" is set to "false" (temporarily).
int TerminalDisplay::textWidth(const int startColumn, const int length, const int line) const
{
  QFontMetrics fm(font());
  int result = 0;
  for (int column = 0; column < length; column++)
  {
    auto c = _image[loc(startColumn + column, line)];
    // Take care of double-column characters and those with small widths.
    // Exclude line characters, as some of them are ambiguous ('A') [1]
    // [1] http://www.unicode.org/Public/UCD/latest/ucd/EastAsianWidth.txt
    if (_fixedFont_original && !isLineChar(c))
    { // c == 0 may happen here after a double-column character
        result += fm.horizontalAdvance(QLatin1Char(REPCHAR[0]));
    }
    else
    {
        result += fm.horizontalAdvance(QChar(static_cast<uint>(c.character)));
    }
  }
  return result;
}

QRect TerminalDisplay::calculateTextArea(int topLeftX, int topLeftY, int startColumn, int line, int length) {
  int left = _fixedFont ? _fontWidth * startColumn : textWidth(0, startColumn, line);
  int top = _fontHeight * line;
  int width = _fixedFont ? _fontWidth * length : textWidth(startColumn, length, line);
  return {_leftMargin + topLeftX + left,
               _topMargin + topLeftY + top,
               width,
               _fontHeight};
}

// Per-style run assembly shared by the legacy (QPainter) drawContents() and the
// GPU (scene-graph) buildGpuNodes(). This is a verbatim lift of the original
// drawContents() cell-walk: same clamping, same buffer sizing, same
// extended/combining-char expansion, same run-break predicate (which mutates
// _fixedFont-derived flags and reads charAdvance()), same wide-char trailing-cell
// adjustment, and the same double-height line skip. Each maximal run is handed to
// 'emit' fully formed; the two renderers diverge only in how they DRAW a run, not
// in how runs are formed. const: it reads _image / _lineProperties and emits;
// the per-run _fixedFont toggle the legacy loop used purely to bias
// calculateTextArea() is folded into runTextArea() (via TextRun::lineDraw), so no
// member mutation happens here.
void TerminalDisplay::walkVisibleRuns(const QRect& rect,
                                      const std::function<void(const TextRun&)>& emitRun) const
{
  if(!_image)
      return;

  QPoint tL  = contentsRect().topLeft();
  int    tLx = tL.x();
  int    tLy = tL.y();

  int lux = qMin(_usedColumns-1, qMax(0,(rect.left()   - tLx - _leftMargin ) / _fontWidth));
  int luy = qMin(_usedLines-1,   qMax(0,(rect.top()    - tLy - _topMargin  ) / _fontHeight));
  int rlx = qMin(_usedColumns-1, qMax(0,(rect.right()  - tLx - _leftMargin ) / _fontWidth));
  int rly = qMin(_usedLines-1,   qMax(0,(rect.bottom() - tLy - _topMargin  ) / _fontHeight));

  // Per-cell advances come from charAdvance() (per-codepoint cache), so no
  // per-frame QFontMetrics is needed here on the render thread.
  const int numberOfColumns = _usedColumns;
  std::wstring unistr;
  unistr.reserve(numberOfColumns);
  for (int y = luy; y <= rly; y++)
  {
    quint32 c = _image[loc(lux,y)].character;
    int x = lux;
    if(!c && x)
      x--; // Search for start of multi-column character
    for (; x <= rlx; x++)
    {
      int len = 1;
      int p = 0;

      // reset our buffer to the number of columns
      int bufferSize = numberOfColumns;
      unistr.resize(bufferSize);

      // is this a single character or a sequence of characters ?
      if ( _image[loc(x,y)].rendition & RE_EXTENDED_CHAR )
      {
        // sequence of characters
        ushort extendedCharLength = 0;
        uint* chars = ExtendedCharTable::instance
                        .lookupExtendedChar(_image[loc(x,y)].character,extendedCharLength);
        if (chars)
        {
            Q_ASSERT(extendedCharLength > 1);
            bufferSize += extendedCharLength - 1;
            unistr.resize(bufferSize);
            for ( int index = 0 ; index < extendedCharLength ; index++ )
            {
                Q_ASSERT( p < bufferSize );
                unistr[p++] = chars[index];
            }
        }
      }
      else
      {
        // single character
        c = _image[loc(x,y)].character;
        if (c)
        {
             Q_ASSERT( p < bufferSize );
             unistr[p++] = c; //fontMap(c);
        }
      }

      bool lineDraw = isLineChar(_image[loc(x,y)]);
      bool doubleWidth = (_image[ qMin(loc(x,y)+1,_imageSize) ].character == 0);
      int charWidth = charAdvance(c);
      bool bigWidth = _fixedFont && !doubleWidth && charWidth > _fontWidth;
      bool tooWide = bigWidth && charWidth >= 2 * _fontWidth;
      // Run-break width gates (slack-tolerant): a glyph forces its own run only
      // when its advance differs from the cell by MORE than the rounding headroom
      // (advanceIsNarrow/advanceIsWide). Strict `< _fontWidth` would read every
      // ordinary cell as narrow on macOS (charAdvance == _fontWidth-1) and break
      // per-cell. `bigWidth`/`tooWide` above stay STRICT — they drive the clamp-
      // draw, not just consolidation.
      bool breakSmall = _fixedFont && c && advanceIsNarrow(charWidth);
      bool breakBig   = _fixedFont && !doubleWidth && advanceIsWide(charWidth);
      CharacterColor currentForeground = _image[loc(x,y)].foregroundColor;
      CharacterColor currentBackground = _image[loc(x,y)].backgroundColor;
      quint8 currentRendition = _image[loc(x,y)].rendition;

      quint32 nxtC = 0;
      bool nxtDoubleWidth = false;
      int nxtCharWidth = 0;
      while (x+len <= rlx &&
             _image[loc(x+len,y)].foregroundColor == currentForeground &&
             _image[loc(x+len,y)].backgroundColor == currentBackground &&
             _image[loc(x+len,y)].rendition == currentRendition &&
             (nxtDoubleWidth = (_image[qMin(loc(x+len,y)+1,_imageSize)].character == 0)) == doubleWidth &&
             !breakSmall &&
             !(_fixedFont && (nxtC = _image[loc(x+len,y)].character) && advanceIsNarrow(nxtCharWidth = charAdvance(nxtC))) &&
             !breakBig &&
             !(_fixedFont && !nxtDoubleWidth && nxtC && advanceIsWide(nxtCharWidth)) &&
             isLineChar(_image[loc(x+len,y)]) == lineDraw) // Assignment!
      {
        c = _image[loc(x+len,y)].character;
        if (_image[loc(x+len,y)].rendition & RE_EXTENDED_CHAR)
        {
            // sequence of characters
            ushort extendedCharLength = 0;
            const uint* chars = ExtendedCharTable::instance.lookupExtendedChar(c, extendedCharLength);
            if (chars)
            {
              Q_ASSERT(extendedCharLength > 1);
              bufferSize += extendedCharLength - 1;
              unistr.resize(bufferSize);
              for ( int index = 0 ; index < extendedCharLength ; index++ )
              {
                Q_ASSERT( p < bufferSize );
                unistr[p++] = chars[index];
              }
            }
        }
        else
        {
            // single character
            if (c)
            {
                Q_ASSERT( p < bufferSize );
                unistr[p++] = c; //fontMap(c);
            }
        }

        if (doubleWidth) // assert((_image[loc(x+len,y)+1].character == 0)), see above if condition
          len++; // Skip trailing part of multi-column character
        len++;
      }
      if ((x+len < _usedColumns) && (!_image[loc(x+len,y)].character))
        len++; // Adjust for trailing part of multi-column character

      unistr.resize(p);

      TextRun run;
      run.column       = x;
      run.line         = y;
      run.length       = len;
      run.text         = unistr;
      run.style        = &_image[loc(x,y)];
      run.tooWide      = tooWide;
      run.lineDraw     = lineDraw;
      run.lineProperty = (y < _lineProperties.size()) ? _lineProperties[y] : LINE_DEFAULT;
      emitRun(run);

      if (y < _lineProperties.size()-1)
      {
         //double-height _lines are represented by two adjacent _lines
         //containing the same characters
         //both _lines will have the LINE_DOUBLEHEIGHT attribute.
         //If the current line has the LINE_DOUBLEHEIGHT attribute,
         //we can therefore skip the next line
         if (_lineProperties[y] & LINE_DOUBLEHEIGHT)
             y++;
      }

      x += len - 1;
    }
  }
}

// Logical-pixel area for a run, mirroring calculateTextArea(0,0,column,line,
// length) with the legacy per-run line-draw override folded in: the original
// loop temporarily set _fixedFont = false for line-draw runs purely so this
// area calc takes the non-fixed-font branch. contentsRect().topLeft() is always
// (0,0) here, so the topLeftX/topLeftY terms drop out.
QRect TerminalDisplay::runTextArea(const TextRun& run) const
{
  const bool effFixedFont = run.lineDraw ? false : _fixedFont;
  const int left  = effFixedFont ? _fontWidth * run.column
                                  : textWidth(0, run.column, run.line);
  const int top   = _fontHeight * run.line;
  const int width = effFixedFont ? _fontWidth * run.length
                                  : textWidth(run.column, run.length, run.line);
  return { _leftMargin + left, _topMargin + top, width, _fontHeight };
}

void TerminalDisplay::drawContents(QPainter &paint, const QRect &rect)
{
  // The pan is the painter's: the areas below are the ones of the text without
  // it, so the rounding for a double-width line comes out the same at any pan.
  paint.translate(-_panOffset, 0);

  // Legacy software renderer: walk runs (shared) and draw each via QPainter,
  // preserving the original DECDWL/DECDHL world-transform sequence exactly.
  walkVisibleRuns(rect, [&](const TextRun& run)
  {
     // Create a text scaling matrix for double width and double height lines.
     QTransform textScale;
     if (run.lineProperty & LINE_DOUBLEWIDTH)
         textScale.scale(2,1);
     if (run.lineProperty & LINE_DOUBLEHEIGHT)
         textScale.scale(1,2);

     //Apply text scaling matrix.
     paint.setWorldTransform(textScale, true);

     //calculate the area in which the text will be drawn
     QRect textArea = runTextArea(run).translated(_panOffset, 0);

     //move the calculated area to take account of scaling applied to the painter.
     //the position of the area from the origin (0,0) is scaled
     //by the opposite of whatever
     //transformation has been applied to the painter.  this ensures that
     //painting does actually start from textArea.topLeft()
     //(instead of textArea.topLeft() * painter-scale)
     textArea.moveTopLeft( textScale.inverted().map(textArea.topLeft()) );

     //paint text fragment
     drawTextFragment(paint,
                      textArea,
                      run.text,
                      run.style,
                      run.tooWide);

     //reset back to single-width, single-height _lines
     paint.setWorldTransform(textScale.inverted(), true);
  });

  paint.translate(_panOffset, 0);
}

void TerminalDisplay::blinkEvent()
{
  if (!_allowBlinkingText) return;

  _blinking = !_blinking;

  //TODO:  Optimize to only repaint the areas of the widget
  // where there is blinking text
  // rather than repainting the whole widget.
  update();
}

QRect TerminalDisplay::imageToWidget(const QRect& imageArea) const
{
    QRect result;
    result.setLeft( _leftMargin + _fontWidth * imageArea.left() );
    result.setTop( _topMargin + _fontHeight * imageArea.top() );
    result.setWidth( _fontWidth * imageArea.width() );
    result.setHeight( _fontHeight * imageArea.height() );

    return result;
}

void TerminalDisplay::updateCursor()
{
  // Repaint the cell the cursor is DRAWN in (see cursorCell()). Repainting its
  // screen cell while the window was not at the bottom repainted a cell above
  // the cursor and the block stayed solid; one line short, the dirty rect's 1px
  // margin reached the cursor's top pixel row, which alone blinked.
  QRect cursorRect = imageToWidget( QRect(cursorCell(),QSize(1,1)) );
  // Panned out of view, there is nothing to repaint -- and a rectangle outside
  // the item repaints all of it.
  if (_panRange > 0 && !cursorRect.intersects(contentsRect()))
    return;
  update(cursorRect);
}

void TerminalDisplay::blinkCursorEvent()
{
  _cursorBlinking = !_cursorBlinking;
  updateCursor();
}

/* ------------------------------------------------------------------------- */
/*                                                                           */
/*                                  Resizing                                 */
/*                                                                           */
/* ------------------------------------------------------------------------- */

void TerminalDisplay::resizeEvent(QResizeEvent*)
{
  updateImageSize();
  processFilters();
}

void TerminalDisplay::propagateSize()
{
  if (_isFixedSize)
  {
     setSize(_columns, _lines);
     //QWidget::setFixedSize(sizeHint());
     //parentWidget()->adjustSize();
     //parentWidget()->setFixedSize(parentWidget()->sizeHint());
     return;
  }
  if (_image)
     updateImageSize();
}

void TerminalDisplay::updateImageSize()
{
  Character* oldimg = _image;
  int oldlin = _lines;
  int oldcol = _columns;
  const int oldPanRange = _panRange;
  const int oldPanOffset = _panOffset;

  makeImage();

  // copy the old image to reduce flicker
  int lines = qMin(oldlin,_lines);
  int columns = qMin(oldcol,_columns);

  if (oldimg)
  {
    for (int line = 0; line < lines; line++)
    {
      memcpy((void*)&_image[_columns*line],
             (void*)&oldimg[oldcol*line],columns*sizeof(Character));
    }
    delete[] oldimg;
  }

  const bool shouldFreezeScreenWindowNow =
      _screenWindow &&
      !_screenWindowResizeFrozen &&
      m_session &&
      !_onlooker &&
      oldlin > 1 &&
      oldcol > 1 &&
      m_session->shouldDeferResize(_lines, _columns);

  if (shouldFreezeScreenWindowNow)
      setScreenWindowResizeFrozen(true);

  if (_screenWindow) {
      if (!_screenWindowResizeFrozen) {
          _screenWindow->setWindowLines(_lines);
      } else {
          // A held resize keeps the window from growing past the rows the
          // emulator still has, but never leaves it taller than the display:
          // only the window's top rows are drawn, so its last rows (the
          // prompt, an AI tool's input box) would be cut off while the window
          // still counts as being at the bottom.
          const Screen *screen = _screenWindow->screen();
          const int heldLines = screen
              ? qMax(_screenWindow->windowLines(), screen->getLines())
              : _screenWindow->windowLines();
          _screenWindow->setWindowLines(qMin(_lines, heldLines));
      }
  }

  _resizing = (oldlin!=_lines) || (oldcol!=_columns);

  if ( _resizing )
  {
      showResizeNotification();
      emitCurrentSizeIfActive();
  }

  _resizing = false;
  updatePromptTags();   // the margins and the grid may have moved

  if (_panRange != oldPanRange || _panOffset != oldPanOffset)
      emit panChanged();
}

void TerminalDisplay::setScreenWindowResizeFrozen(bool frozen)
{
    if (_screenWindowResizeFrozen == frozen)
        return;

    _screenWindowResizeFrozen = frozen;

    if (!frozen)
        applyCurrentScreenWindowSize();
}

void TerminalDisplay::applyCurrentScreenWindowSize()
{
    if (!_screenWindow)
        return;

    _screenWindow->setWindowLines(_lines);

    if (isVisible()) {
        updateImage();
        processFilters();
    } else if (_sessionSizeActive) {
        scheduleVisibleRepaint();
    }
}

/* ------------------------------------------------------------------------- */
/*                                                                           */
/*                                Scrollbar                                  */
/*                                                                           */
/* ------------------------------------------------------------------------- */

void TerminalDisplay::scrollBarPositionChanged(int)
{
  if ( !_screenWindow )
      return;

  // Land the MODEL at the new position on every tick: scrollTo()/setTrackOutput()
  // are cheap and must run per tick so the final position is correct regardless
  // of how the burst is coalesced. The QML scrollbar notification is cheap too,
  // so keep it live per tick.
  _screenWindow->scrollTo( _scrollBar->value() );

  // if the thumb has been moved to the bottom of the _scrollBar then set
  // the display to automatically track new output,
  // that is, scroll down automatically
  // to how new _lines as they are added
  const bool atEndOfOutput = (_scrollBar->value() == _scrollBar->maximum());
  _screenWindow->setTrackOutput( atEndOfOutput );

  // QMLTermWidget: notify qml side of the change only when needed.
  emit scrollbarValueChanged();

  // Coalesce the EXPENSIVE repaint. A trackpad/wheel fling emits many ticks per
  // displayed frame; running a full updateImage() (cell-diff marks every shifted
  // line dirty -> drawContents re-shapes the whole grid) per tick is the scroll
  // CPU cost. Restart a 0ms single-shot timer instead, so a burst collapses to
  // ONE updateImage() once the burst settles, at the final (already-applied)
  // model position. scrollRepaintTimeout() guarantees that final frame is never
  // dropped. Output/keystroke-driven updateImage() stays immediate (those callers
  // invoke updateImage() directly, not through here); the cursor-blink repaint
  // (blinkCursorEvent) is a separate path and is unaffected.
  _scrollRepaintPending = true;
  _scrollRepaintTimer->start();
}

void TerminalDisplay::scrollRepaintTimeout()
{
  // Burst settled: paint exactly once at the final scroll position. Always run
  // updateImage() when a repaint is pending so the settled frame is captured and
  // the downstream burn-in / imagePainted re-arm sees the correct final image.
  if (!_scrollRepaintPending)
      return;
  _scrollRepaintPending = false;
  updateImage();
}

void TerminalDisplay::setScroll(int cursor, int slines)
{
  const int maxScrollValue = std::max(0, slines - _lines);
  const int boundedCursor = qBound(0, cursor, maxScrollValue);

  // update _scrollBar if the range or value has changed,
  // otherwise return
  //
  // setting the range or value of a _scrollBar will always trigger
  // a repaint, so it should be avoided if it is not necessary
  if ( _scrollBar->minimum() == 0                 &&
       _scrollBar->maximum() == maxScrollValue   &&
       _scrollBar->value()   == boundedCursor )
  {
        return;
  }

  disconnect(_scrollBar, SIGNAL(valueChanged(int)), this, SLOT(scrollBarPositionChanged(int)));
  _scrollBar->setRange(0,maxScrollValue);
  _scrollBar->setSingleStep(1);
  _scrollBar->setPageStep(_lines);
  _scrollBar->setValue(boundedCursor);
  connect(_scrollBar, SIGNAL(valueChanged(int)), this, SLOT(scrollBarPositionChanged(int)));
}

void TerminalDisplay::scrollToEnd()
{
  disconnect(_scrollBar, SIGNAL(valueChanged(int)), this, SLOT(scrollBarPositionChanged(int)));
  _scrollBar->setValue( _scrollBar->maximum() );
  connect(_scrollBar, SIGNAL(valueChanged(int)), this, SLOT(scrollBarPositionChanged(int)));

  _screenWindow->scrollTo( _scrollBar->value() + 1 );
  _screenWindow->setTrackOutput( _screenWindow->atEndOfOutput() );
}

void TerminalDisplay::setScrollBarPosition(QTermWidget::ScrollBarPosition position)
{
  if (_scrollbarLocation == position)
      return;

  if ( position == QTermWidget::NoScrollBar )
     _scrollBar->hide();
  else
     _scrollBar->show();

  _topMargin = _leftMargin = 1;
  _scrollbarLocation = position;

  propagateSize();
  update();
}

void TerminalDisplay::mousePressEvent(QMouseEvent* ev)
{
  // A press starts a fresh motion baseline: the next drag-motion report must
  // always be emitted even if it lands on the cell where the previous gesture's
  // motion ended (see _lastMouseMoveCell coalescing in mouseMoveEvent).
  _lastMouseMoveCell = QPoint(-1, -1);

  // The text must not move under the pointer from here on.
  stopFollowingTyping();

  if ( _possibleTripleClick && (ev->button()==Qt::LeftButton) ) {
    mouseTripleClickEvent(ev);
    return;
  }

  if ( !contentsRect().contains(ev->pos()) ) return;

  if ( !_screenWindow ) return;

  // Clear keyboard selection on any mouse click
  if (_kbSelActive) {
      _kbSelActive = false;
      _screenWindow->clearSelection();
  }

  int charLine;
  int charColumn;
  getCharacterPosition(ev->pos(),charLine,charColumn);
  QPoint pos = QPoint(charColumn,charLine);

  if ( ev->button() == Qt::LeftButton)
  {
    // iTerm2-style Option+click cursor positioning: send arrow-key escapes
    // so any line editor (readline, Claude CLI prompt, etc.) moves its caret
    // to the clicked cell. Only fires when mouse reporting is OFF
    // (_mouseMarks == true) so TUIs with their own mouse handling
    // (e.g. vim with `:set mouse=a`) keep working unmodified. Bare Option
    // only — any other modifier falls through to the normal selection path.
    // Skipped while the user has scrolled into scrollback so a click on
    // historical content still starts a normal selection.
    if (_mouseMarks
        && ev->modifiers() == Qt::AltModifier
        && _scrollBar->value() == _scrollBar->maximum())
    {
      const QPoint cursorPos = _screenWindow->cursorPosition();
      const int cols = _columns > 0 ? _columns : 1;
      const int delta = (charLine - cursorPos.y()) * cols
                      + (charColumn - cursorPos.x());
      if (delta != 0)
      {
        const char* seq = (delta > 0) ? "\033[C" : "\033[D";
        const QByteArray payload = QByteArray(seq, 3).repeated(qAbs(delta));
        emit sendStringToEmu(payload.constData());
      }
      return; // consume — do not start a selection
    }

    _lineSelectionMode = false;
    _wordSelectionMode = false;

    emit isBusySelecting(true); // Keep it steady...
    // Drag only when the Control key is hold
    bool selected = false;

    // The receiver of the testIsSelected() signal will adjust
    // 'selected' accordingly.
    //emit testIsSelected(pos.x(), pos.y(), selected);

    selected =  _screenWindow->isSelected(pos.x(),pos.y());

    if ((!_ctrlDrag || ev->modifiers() & Qt::ControlModifier) && selected ) {
      // The user clicked inside selected text
      dragInfo.state = diPending;
      dragInfo.start = ev->pos();
    }
    else {
      // No reason to ever start a drag event
      dragInfo.state = diNone;

      _preserveLineBreaks = !( ( ev->modifiers() & Qt::ControlModifier ) && !(ev->modifiers() & Qt::AltModifier) );
      _columnSelectionMode = (ev->modifiers() & Qt::AltModifier) && (ev->modifiers() & Qt::ControlModifier);

      _screenWindow->clearSelection();

      if (_mouseMarks || (ev->modifiers() & Qt::ShiftModifier))
      {
        //emit clearSelectionSignal();
        pos.ry() += _scrollBar->value();
        _iPntSel = _pntSel = pos;
        _actSel = 1; // left mouse button pressed but nothing selected yet.

      }
      else
      {
        emit mouseSignal( 0, charColumn + 1, charLine + 1 +_scrollBar->value() -_scrollBar->maximum() , 0);
      }

      // Hotspot activation (Cmd+click) is handled in QML, not here.
    }
  }
  else if ( ev->button() == Qt::MiddleButton )
  {
    if ( _mouseMarks || (ev->modifiers() & Qt::ShiftModifier) )
      emitSelection(true,ev->modifiers() & Qt::ControlModifier);
    else
      emit mouseSignal( 1, charColumn +1, charLine +1 +_scrollBar->value() -_scrollBar->maximum() , 0);
  }
  else if ( ev->button() == Qt::RightButton )
  {
    if (_mouseMarks || (ev->modifiers() & Qt::ShiftModifier))
        emit configureRequest(ev->pos());
    else
        emit mouseSignal( 2, charColumn +1, charLine +1 +_scrollBar->value() -_scrollBar->maximum() , 0);
  }
}

QList<QAction*> TerminalDisplay::filterActions(const QPoint& position)
{
  flushPendingFilters(); // consumer: ensure hotspots are fresh
  int charLine, charColumn;
  getCharacterPosition(position,charLine,charColumn);

  Filter::HotSpot* spot = _filterChain->hotSpotAt(charLine,charColumn);

  return spot ? spot->actions() : QList<QAction*>();
}

int TerminalDisplay::hotSpotTypeAt(int x, int y)
{
    flushPendingFilters(); // consumer: ensure hotspots are fresh
    int charLine, charColumn;
    getCharacterPosition(QPointF(x, y), charLine, charColumn);
    const BrokenLink broken = linkAt(x, y);
    if (!broken.url.isEmpty())
        return static_cast<int>(Filter::HotSpot::Link);
    Filter::HotSpot* spot = _filterChain->hotSpotAt(charLine, charColumn);
    return spot ? static_cast<int>(spot->type()) : 0;
}

void TerminalDisplay::openLink(const QUrl &url)
{
    const QString scheme = url.scheme().toLower();
    const bool web = scheme == QLatin1String("http") || scheme == QLatin1String("https");
    if (web && isSignalConnected(QMetaMethod::fromSignal(&TerminalDisplay::webLinkActivated))) {
        emit webLinkActivated(url);
        return;
    }
    if (web || scheme == QLatin1String("mailto"))
        QDesktopServices::openUrl(url);
}

// Copies or opens @p url, a link over several rows or one the program marked,
// which is no hotspot's own text. False for an action that is neither.
bool TerminalDisplay::activateBrokenUrl(QString url, const QString& action)
{
    if (action == QLatin1String("copy-action")) {
        QApplication::clipboard()->setText(url);
        return true;
    }
    if (action.isEmpty() || action == QLatin1String("open-action") || action == QLatin1String("click-action")) {
        if (!url.contains(QLatin1String("://")))
            url.prepend(QLatin1String("http://"));
        openLink(QUrl(url));
        return true;
    }
    return false;
}

bool TerminalDisplay::activateHotSpotAt(int x, int y, const QString& action)
{
    flushPendingFilters(); // consumer: ensure hotspots are fresh
    int charLine, charColumn;
    getCharacterPosition(QPointF(x, y), charLine, charColumn);
    const BrokenLink broken = linkAt(x, y);
    if (!broken.url.isEmpty())
        return activateBrokenUrl(broken.url, action);
    Filter::HotSpot* spot = _filterChain->hotSpotAt(charLine, charColumn);
    if (spot) {
        spot->activate(action);
        return true;
    }

    return false;
}

QString TerminalDisplay::hotSpotFilePathAt(int x, int y)
{
    flushPendingFilters(); // consumer (Mac file-open): ensure hotspots are fresh
    int charLine, charColumn;
    getCharacterPosition(QPointF(x, y), charLine, charColumn);
    Filter::HotSpot* spot = _filterChain->hotSpotAt(charLine, charColumn);
    if (spot && spot->type() == Filter::HotSpot::FilePath) {
        auto *fpSpot = static_cast<FilePathFilter::HotSpot*>(spot);
        // In one arg() call: the path, the terminal's text, can hold a %1 itself.
        return QString(QLatin1String("%1:%2:%3")).arg(fpSpot->filePath(), QString::number(fpSpot->lineNumber()),
                                                      QString::number(fpSpot->columnNumber()));
    }
    return QString();
}

// Read non-whitespace text from a screen line starting at startCol.
// Returns the trimmed text (no trailing spaces).
static QString readLineText(const Character* image, int columns, int line, int startCol)
{
    if (!image || startCol >= columns)
        return QString();

    const Character* lineStart = image + line * columns;
    QString result;
    result.reserve(columns - startCol);

    int lastNonSpace = startCol - 1;
    for (int col = startCol; col < columns; ++col) {
        wchar_t wc = lineStart[col].character;
        if (wc == 0)
            break;
        result += QChar((uint)wc);
        if (wc != L' ')
            lastNonSpace = col;
    }

    // Trim trailing spaces
    int len = lastNonSpace - startCol + 1;
    if (len <= 0)
        return QString();
    return result.left(len);
}

// Check if a line of text looks like a URL continuation
// (no spaces, starts with a URL-valid character).
static bool isUrlContinuation(const QString& line)
{
    if (line.isEmpty())
        return false;
    // Spaces in the middle mean it's not a URL
    if (line.contains(QLatin1Char(' ')))
        return false;
    QChar first = line.at(0);
    return first == QLatin1Char('/') || first == QLatin1Char('?') ||
           first == QLatin1Char('&') || first == QLatin1Char('#') ||
           first == QLatin1Char('%') || first == QLatin1Char('.') ||
           first == QLatin1Char('-') || first == QLatin1Char('~') ||
           first == QLatin1Char('=') || first == QLatin1Char('+') ||
           first == QLatin1Char('_') || first == QLatin1Char(':') ||
           first == QLatin1Char('@') || first == QLatin1Char(';') ||
           first.isLetterOrNumber();
}

// The text of row @p line from its first character that is no space, whose
// column goes to @p startCol. Rows are numbered from the top of the window; one
// above it (a negative number) or below it is read from the history or the
// screen. Empty for a blank row, and past either end.
QString TerminalDisplay::rowText(int line, int &startCol) const
{
    startCol = -1;
    if (!_screenWindow || !_screenWindow->screen() || !_image || _columns <= 0)
        return QString();
    QVector<Character> cells;
    const Character* row = nullptr;
    if (line >= 0 && line < qMin(_lines, _screenWindow->windowLines())) {
        row = _image + line * _columns;
    } else {
        const int at = _screenWindow->currentLine() + line;
        if (at < 0 || at >= _screenWindow->lineCount())
            return QString();
        cells.resize(_columns);
        _screenWindow->screen()->getLineStart(cells.data(), _columns, at);
        row = cells.constData();
    }
    for (int col = 0; col < _columns; ++col) {
        const wchar_t wc = row[col].character;
        if (wc != L' ' && wc != 0) {
            startCol = col;
            return readLineText(row, _columns, 0, col);
        }
    }
    return QString();
}

// The runs of columns [first, second) of link @p number (Character::link) on a
// row of the screen; none on a row that is not there.
QVector<QPair<int, int>> TerminalDisplay::markedRuns(int line, quint16 number) const
{
    QVector<QPair<int, int>> runs;
    if (!_image || line < 0 || line >= _usedLines)
        return runs;
    for (int col = 0; col < _usedColumns; ++col) {
        if (_image[loc(col, line)].link != number)
            continue;
        if (runs.isEmpty() || runs.last().second != col)
            runs.append({col, col});
        runs.last().second = col + 1;
    }
    return runs;
}

// What one reads of link @p number on a row: the words it has a part of, whole,
// as the rest of a word may be text of another link, or of none.
QString TerminalDisplay::markedText(int line, quint16 number) const
{
    QString text;
    int read = 0;
    const auto runs = markedRuns(line, number);
    for (auto [start, end] : runs) {
        while (start > read && !_image[loc(start - 1, line)].isSpace())
            --start;
        while (end < _usedColumns && !_image[loc(end, line)].isSpace())
            ++end;
        if (start > read)
            text += QLatin1Char(' ');
        for (int col = qMax(start, read); col < end; ++col) {
            const Character& ch = _image[loc(col, line)];
            if (ch.character == 0)
                continue;   // the second half of a wide one
            const bool single = !(ch.rendition & RE_EXTENDED_CHAR) && ch.character < 0x10000;
            text += single ? QChar(char16_t(ch.character)) : QChar(QChar::ReplacementCharacter);
        }
        read = qMax(read, end);
    }
    return text.trimmed();
}

// Whether the web addresses in @p text are of @p host: 1 when all are, -1 when
// one is not, 0 when there are none. One after a '=' does not count: it is a
// piece of a longer address, of which this may be a row in the middle.
static int showsHost(const QString& text, const QString& host)
{
    static const QRegularExpression address(QStringLiteral("=?(?:https?://|www\\.)[^\\s<>'\"]*"),
                                            QRegularExpression::CaseInsensitiveOption);
    int shows = 0;
    for (auto match = address.globalMatch(text); match.hasNext();) {
        QString url = match.next().captured();
        if (url.startsWith(QLatin1Char('=')))
            continue;
        if (!url.contains(QLatin1String("://")))
            url.prepend(QLatin1String("http://"));
        if (QUrl(UrlFilter::trimUrlBoundary(url)).host() != host)
            return -1;
        shows = 1;
    }
    return shows;
}

// The link the program marked at a pixel position (OSC 8), with the rows of the
// screen from the first to the last that show a part of it.
//
// Its address is the program's word alone, and shows nowhere. Where the text
// reads as an address of another host, the mark does not count and the text is
// handled as if it had none: one opens, or copies, the address one reads.
TerminalDisplay::BrokenLink TerminalDisplay::markedLinkAt(int x, int y) const
{
    if (!_image || !_screenWindow || !_screenWindow->screen())
        return {};
    // The cell the pointer is on: getCharacterPosition() gives the nearest edge
    // between two, so the next cell from the middle of one on.
    int line, column;
    getCharacterPosition(QPointF(x - _fontWidth / 2, y), line, column);
    if (line < 0 || column >= _usedColumns)
        return {};
    const quint16 number = _image[loc(column, line)].link;
    BrokenLink link;
    link.url = _screenWindow->screen()->linkUrl(number);
    if (link.url.isEmpty())
        return {};

    // The text is read a row at a time, with those right above and below. A row
    // can begin with an address that is a piece of the link's own, broken there:
    // it is when the rows read as one have the link's address from its start.
    const QString host = QUrl(link.url).host();
    QString text;
    bool misleads = false;
    int row = line;
    while (!markedRuns(row - 1, number).isEmpty())
        --row;
    for (; !markedRuns(row, number).isEmpty(); ++row) {
        const QString part = markedText(row, number);
        misleads = misleads || showsHost(part, host) < 0;
        text += part;
    }
    if (misleads && showsHost(text, host) <= 0)
        return {};

    for (row = 0; row < _usedLines; ++row) {
        const auto runs = markedRuns(row, number);
        if (runs.isEmpty())
            continue;
        if (link.spans.isEmpty())
            link.firstLine = row;
        link.spans.resize(row - link.firstLine + 1);    // none on the rows in between
        link.spans.last() = {runs.first().first, runs.last().second};
        link.runs.insert(row, runs);
    }
    return link;
}

// The link at a pixel position that the filter does not find, or not whole: one
// the program marked comes before one read from its rows.
TerminalDisplay::BrokenLink TerminalDisplay::linkAt(int x, int y) const
{
    const BrokenLink marked = markedLinkAt(x, y);
    if (!marked.url.isEmpty())
        return marked;
    int charLine, charColumn;
    getCharacterPosition(QPointF(x, y), charLine, charColumn);
    return brokenLinkAt(charLine, charColumn);
}

// Where the web link that ends the row @p text starts in it, -1 for none: in its
// last word, after an opening bracket or quote if it has one.
static int urlStartInRow(const QString& text)
{
    int at = text.lastIndexOf(QLatin1Char(' ')) + 1;
    while (at < text.length() && QStringLiteral("([{<\"'`").contains(text.at(at)))
        ++at;
    const QStringView word = QStringView(text).mid(at);
    return word.startsWith(QLatin1String("http://")) || word.startsWith(QLatin1String("https://")) ||
           word.startsWith(QLatin1String("www.")) ? at : -1;
}

// The web link at a position when it takes several rows. A program that breaks
// its text itself, as Claude Code does, ends each row with a newline, so the
// rows are not marked LINE_WRAPPED and the filter finds the first one alone; a
// row too wide for the pane is wrapped by the terminal besides, to the left
// edge. So the rows are read as text: up from the position to the one the link
// starts on, and from there down, above and below the window too, where the
// filter sees nothing. A URL may hold another ("...&continue=https://..."),
// which the filter finds as a link of its own: the one it is part of is meant.
TerminalDisplay::BrokenLink TerminalDisplay::brokenLinkAt(int charLine, int charColumn) const
{
    // More rows than a link takes: the most a move of the pointer reads
    static const int MaxRows = 64;

    int col;
    QString text = rowText(charLine, col);
    if (charColumn < col || charColumn >= col + text.length())
        return {};

    // The row the link starts on. A row it carries on at lines up with the link
    // or is indented more, but for one the terminal wrapped itself.
    int head = charLine, at = urlStartInRow(text), startCol = col;
    if (at >= 0 && charColumn < col + at)
        return {};
    while (at < 0) {
        if (!isUrlContinuation(text) || charLine - --head > MaxRows)
            return {};
        text = rowText(head, col);
        at = urlStartInRow(text);
        const bool fillsRow = col + text.length() >= _columns;
        if (at >= 0 && !fillsRow && col + at > startCol)
            return {};
        if (fillsRow)
            startCol = col;
    }

    BrokenLink link;
    const auto addRow = [&](int line, const QString& part, int partCol) {
        link.url += part;
        if (line >= 0 && line < _screenWindow->windowLines()) {
            if (link.spans.isEmpty())
                link.firstLine = line;
            link.spans.append({partCol, partCol + int(part.length())});
        }
    };
    addRow(head, text.mid(at), col + at);
    int rows = 1;
    for (; rows <= 2 * MaxRows; ++rows) {
        text = rowText(head + rows, col);
        if (!isUrlContinuation(text) || urlStartInRow(text) >= 0)
            break;
        addRow(head + rows, text, col);
    }
    if (rows == 1)
        return {};  // on one row, or followed by other text: the filter's own
    link.url = UrlFilter::trimUrlBoundary(link.url);
    return link;
}

QString TerminalDisplay::hotSpotTextAt(int x, int y)
{
    flushPendingFilters(); // consumer: ensure hotspots are fresh
    int charLine, charColumn;
    getCharacterPosition(QPointF(x, y), charLine, charColumn);
    const BrokenLink broken = linkAt(x, y);
    if (!broken.url.isEmpty())
        return broken.url;
    Filter::HotSpot* spot = _filterChain->hotSpotAt(charLine, charColumn);
    if (spot) {
        auto *reSpot = dynamic_cast<RegExpFilter::HotSpot*>(spot);
        if (reSpot && !reSpot->capturedTexts().isEmpty()) {
            const QString text = reSpot->capturedTexts().first();
            const QString url = spot->type() == Filter::HotSpot::Link ? UrlFilter::trimUrlBoundary(text) : QString();
            return url.isEmpty() ? text : url;
        }
    }

    return QString();
}

void TerminalDisplay::setFilePathWorkDir(const QString& dir)
{
    if (_filePathFilter)
        _filePathFilter->setWorkingDirectory(dir);
}

void TerminalDisplay::setFilePathEditorCommand(const QString& cmd)
{
    if (_filePathFilter)
        _filePathFilter->setEditorCommand(cmd);
}

// Find the existing file or folder under a pixel position by scanning the
// terminal line text (see FilePathFilter::findPathInLine). Handles filenames
// with spaces and wrapped lines by checking filesystem existence. Outputs the
// match bounds in terminal grid coordinates; for a path a program broke over
// rows by itself, also the columns it covers on each line, in @p lineSpans.
bool TerminalDisplay::findFilePathAt(int x, int y, bool acrossWords, FilePathFilter::LinePath &match,
                                     int &outStartLine, int &outStartCol, int &outEndLine, int &outEndCol,
                                     QVector<QPair<int, int>> *lineSpans)
{
    outStartLine = outStartCol = outEndLine = outEndCol = 0;
    match = FilePathFilter::LinePath();
    if (lineSpans)
        lineSpans->clear();

    if (!_screenWindow || !_filePathFilter)
        return false;
    // The text of a link the program marked may name a file: the link is meant
    if (!markedLinkAt(x, y).url.isEmpty())
        return false;

    int charLine, charColumn;
    getCharacterPosition(QPointF(x, y), charLine, charColumn);

    const Character* image = _screenWindow->getImage();
    int columns = _screenWindow->windowColumns();
    int totalLines = _screenWindow->windowLines();

    // Walk backward/forward to find the full wrapped line sequence
    auto wrappedFirst = [&](int line) {
        while (line > 0 && line - 1 < _lineProperties.size()
               && (_lineProperties[line - 1] & LINE_WRAPPED))
            line--;
        return line;
    };
    auto wrappedLast = [&](int line) {
        while (line < totalLines - 1 && line < _lineProperties.size()
               && (_lineProperties[line] & LINE_WRAPPED))
            line++;
        return line;
    };
    const int firstLine = wrappedFirst(charLine);
    const int lastLine = wrappedLast(charLine);

    // Decode all lines in the wrapped sequence into one string.
    // Include trailing whitespace so each line is exactly 'columns' chars,
    // allowing reliable index-to-grid conversion (index / columns, index % columns).
    auto decodeLines = [&](int from, int to) {
        QString text;
        {
            QTextStream stream(&text);
            PlainTextDecoder decoder;
            decoder.setTrailingWhitespace(true);
            decoder.begin(&stream);
            for (int ln = from; ln <= to; ln++)
                decoder.decodeLine(&image[ln * columns], columns, 0);
            decoder.end();
        }
        return text;
    };
    const QString lineText = decodeLines(firstLine, lastLine);

    int adjustedColumn = charColumn + (charLine - firstLine) * columns;

    // On a link, search only up to the end of the line, as before: the word
    // search would take the /Users of https://host/Users for the local folder.
    if (acrossWords) {
        flushPendingFilters(); // consumer: ensure hotspots are fresh
        Filter::HotSpot* spot = _filterChain->hotSpotAt(charLine, charColumn);
        if (spot && spot->type() == Filter::HotSpot::Link)
            acrossWords = false;
    }

    const bool onLine = FilePathFilter::findPathInLine(lineText, adjustedColumn,
                                                       _filePathFilter->workingDirectory(),
                                                       acrossWords, match);

    // A TUI wraps its own text: it breaks the row itself, often at a space it
    // then drops, and indents the rest on the next row, which the terminal
    // does not mark LINE_WRAPPED. A path broken that way is looked for over
    // the rows around too, each of them a run of wrapped lines like the one
    // here, and wins when it is longer than the one found on the line.
    if (acrossWords) {
        QStringList rows{lineText};
        QVector<int> rowFirstLine{firstLine};
        int row = 0;
        for (int i = 1, line = firstLine; i < FilePathFilter::maxPathRows && line > 0; ++i) {
            const int from = wrappedFirst(line - 1);
            rows.prepend(decodeLines(from, line - 1));
            rowFirstLine.prepend(from);
            ++row;
            line = from;
        }
        for (int i = 1, line = lastLine; i < FilePathFilter::maxPathRows && line < totalLines - 1; ++i) {
            const int to = wrappedLast(line + 1);
            rows.append(decodeLines(line + 1, to));
            rowFirstLine.append(line + 1);
            line = to;
        }

        FilePathFilter::RowsPath across;
        if (FilePathFilter::findPathAcrossRows(rows, row, adjustedColumn, _filePathFilter->workingDirectory(),
                                               across, &_rowEndCache)
            && !across.spans.isEmpty()
            && (!onLine || across.path.text.length() > match.text.length())) {
            match = across.path;
            // Each span to the lines it covers: [first, second) columns by line
            QMap<int, QPair<int, int>> byLine;
            for (const FilePathFilter::RowSpan& span : std::as_const(across.spans)) {
                for (int i = span.start; i < span.end;) {
                    const int stop = qMin(span.end, (i / columns + 1) * columns);
                    byLine.insert(rowFirstLine.at(span.row) + i / columns,
                                  qMakePair(i % columns, i % columns + (stop - i)));
                    i = stop;
                }
            }
            outStartLine = byLine.firstKey();
            outStartCol = byLine.first().first;
            outEndLine = byLine.lastKey();
            outEndCol = byLine.last().second;
            if (lineSpans) {
                // A line between the spans (a blank one the terminal wrapped
                // into a row) gets no underline
                for (int line = outStartLine; line <= outEndLine; ++line)
                    lineSpans->append(byLine.value(line, qMakePair(0, 0)));
            }
            return true;
        }
    }

    if (!onLine)
        return false;

    outStartLine = firstLine + match.start / columns;
    outStartCol = match.start % columns;
    outEndLine = firstLine + match.end / columns;
    outEndCol = match.end % columns;
    return true;
}

QVariantMap TerminalDisplay::resolveFilePathInfoAt(int x, int y)
{
    QVariantMap info;
    FilePathFilter::LinePath match;
    int sl, sc, el, ec;
    // A click reads the disk afresh, so a file made since the pointer last
    // passed here is found; the hover that follows it reuses what it read.
    _rowEndCache.clear();
    if (!findFilePathAt(x, y, true, match, sl, sc, el, ec))
        return info;
    info.insert(QStringLiteral("path"), match.path);
    info.insert(QStringLiteral("text"), match.text);
    info.insert(QStringLiteral("line"), match.line);
    info.insert(QStringLiteral("column"), match.column);
    info.insert(QStringLiteral("isDir"), match.isDir);
    return info;
}

bool TerminalDisplay::resolveAndOpenFileAt(int x, int y)
{
    FilePathFilter::LinePath match;
    int sl, sc, el, ec;
    _rowEndCache.clear(); // read afresh, as in resolveFilePathInfoAt()
    if (!findFilePathAt(x, y, true, match, sl, sc, el, ec))
        return false;

    if (match.isDir)
        return openFolder(match.path);
    return FilePathFilter::openInEditor(match.path, match.line, match.column);
}

QString TerminalDisplay::extractPathTextBoundsAt(int x, int y, int &outStartLine, int &outStartCol, int &outEndLine, int &outEndCol)
{
    outStartLine = outStartCol = outEndLine = outEndCol = 0;

    if (!_screenWindow)
        return QString();

    int charLine, charColumn;
    getCharacterPosition(QPointF(x, y), charLine, charColumn);

    const Character* image = _screenWindow->getImage();
    int columns = _screenWindow->windowColumns();
    int totalLines = _screenWindow->windowLines();

    int firstLine = charLine;
    while (firstLine > 0 && firstLine - 1 < _lineProperties.size()
           && (_lineProperties[firstLine - 1] & LINE_WRAPPED))
        firstLine--;
    int lastLine = charLine;
    while (lastLine < totalLines - 1 && lastLine < _lineProperties.size()
           && (_lineProperties[lastLine] & LINE_WRAPPED))
        lastLine++;

    QString lineText;
    {
        QTextStream stream(&lineText);
        PlainTextDecoder decoder;
        decoder.setTrailingWhitespace(true);
        decoder.begin(&stream);
        for (int ln = firstLine; ln <= lastLine; ln++)
            decoder.decodeLine(&image[ln * columns], columns, 0);
        decoder.end();
    }

    int adjustedColumn = charColumn + (charLine - firstLine) * columns;

    while (lineText.endsWith(QLatin1Char(' ')))
        lineText.chop(1);
    if (lineText.isEmpty())
        return QString();

    // Without filesystem verification we must treat spaces as word boundaries,
    // otherwise the entire line gets selected as a "path candidate".
    // Scan forward from cursor to find end, backward to find start.
    auto isDelimiter = [](QChar c) {
        return c == QLatin1Char(' ') || c == QLatin1Char('\t') ||
               c == QLatin1Char('|') || c == QLatin1Char('<') ||
               c == QLatin1Char('>') || c == QLatin1Char(';') ||
               c == QLatin1Char('(') || c == QLatin1Char(')') ||
               c == QLatin1Char('\'') || c == QLatin1Char('"') ||
               c == QLatin1Char('`');
    };

    int len = lineText.length();
    int pos = qMin(adjustedColumn, len - 1);
    if (pos < 0 || isDelimiter(lineText.at(pos)))
        return QString();

    int start = pos;
    while (start > 0 && !isDelimiter(lineText.at(start - 1)))
        start--;
    int end = pos;
    while (end < len - 1 && !isDelimiter(lineText.at(end + 1)))
        end++;
    end++; // exclusive

    QString candidate = lineText.mid(start, end - start);
    // Strip trailing punctuation that isn't part of :line:col suffix
    while (candidate.endsWith(QLatin1Char(':')) || candidate.endsWith(QLatin1Char(','))
           || candidate.endsWith(QLatin1Char(';')))
        candidate.chop(1);
    if (candidate.length() < 2)
        return QString();

    static const QRegularExpression suffixRx(QLatin1String(":(\\d+)(?::(\\d+))?$"));

    bool hasDot = false;
    {
        QString pathOnly = candidate;
        auto sm = suffixRx.match(candidate);
        if (sm.hasMatch())
            pathOnly = candidate.left(sm.capturedStart());
        int dotPos = pathOnly.lastIndexOf(QLatin1Char('.'));
        hasDot = (dotPos >= 1 && dotPos < pathOnly.length() - 1);
    }
    bool hasSlash = candidate.contains(QLatin1Char('/'));
    if (!hasDot && !hasSlash)
        return QString();

    outStartLine = firstLine + start / columns;
    outStartCol = start % columns;
    outEndLine = firstLine + end / columns;
    outEndCol = end % columns;
    return candidate;
}

QString TerminalDisplay::extractPathTextAt(int x, int y)
{
    int sl, sc, el, ec;
    return extractPathTextBoundsAt(x, y, sl, sc, el, ec);
}

bool TerminalDisplay::hasSelection() const
{
    return _screenWindow && !_screenWindow->selectedText(false).isEmpty();
}

QString TerminalDisplay::selectedText() const
{
    return _screenWindow ? _screenWindow->selectedText(_preserveLineBreaks) : QString();
}

void TerminalDisplay::copyTextToClipboard(const QString& text)
{
    QMimeData *data = new QMimeData();
    data->setText(text);
    QApplication::clipboard()->setMimeData(data);
}

int TerminalDisplay::updateHoverHotSpot(int x, int y, bool modifierHeld, bool remoteMode)
{
    QRegion previousArea = _mouseOverHotspotArea;
    _modifierHighlight = modifierHeld;
    _hoverLineSpans.clear();
    _hoverLineRuns.clear();

    if (!modifierHeld) {
        _mouseOverHotspotArea = QRegion();
        _hoverFromSmartResolve = false;
        if (!previousArea.isEmpty())
            update(previousArea);
        return 0;
    }

    flushPendingFilters(); // consumer (Cmd-hover): ensure hotspots are fresh

    int charLine, charColumn;
    getCharacterPosition(QPointF(x, y), charLine, charColumn);

    const int leftMargin = _leftMargin;

    // First try filesystem-based smart resolve (handles filenames with spaces,
    // and produces more accurate bounds than regex for complex filenames).
    // Over ssh the files are not here: keep the search up to the line end.
    int sl, sc, el, ec;
    FilePathFilter::LinePath match;
    QVector<QPair<int, int>> lineSpans;
    if (findFilePathAt(x, y, !remoteMode, match, sl, sc, el, ec, &lineSpans)) {
        _hoverFromSmartResolve = true;
        _hoverStartLine = sl;
        _hoverStartCol = sc;
        _hoverEndLine = el;
        _hoverEndCol = ec;
        _hoverLineSpans = lineSpans;
        // Use a bounding rect for repaint region (underline drawn per-line in paintFilters)
        _mouseOverHotspotArea = QRegion();
        QRect bounds;
        bounds.setCoords(0,
                         sl*_fontHeight + _topBaseMargin,
                         _columns*_fontWidth + leftMargin,
                         (el+1)*_fontHeight + _topBaseMargin);
        _mouseOverHotspotArea |= bounds;
        update(_mouseOverHotspotArea | previousArea);
        return static_cast<int>(Filter::HotSpot::FilePath);
    }

    // A link over several rows: each of them that shows, without the indents;
    // or one the program marked
    const BrokenLink broken = linkAt(x, y);
    if (!broken.spans.isEmpty()) {
        _hoverFromSmartResolve = false;
        _hoverLineSpans = broken.spans;
        _hoverLineRuns = broken.runs;
        _hoverStartLine = broken.firstLine;
        _hoverStartCol = broken.spans.first().first;
        _hoverEndLine = broken.firstLine + int(broken.spans.size()) - 1;
        _hoverEndCol = broken.spans.last().second;
        _mouseOverHotspotArea = QRegion(QRect(0, _hoverStartLine*_fontHeight + _topBaseMargin,
                                              _columns*_fontWidth + leftMargin + 1,
                                              (_hoverEndLine - _hoverStartLine + 1)*_fontHeight + 1));
        update(_mouseOverHotspotArea | previousArea);
        return static_cast<int>(Filter::HotSpot::Link);
    }

    // Then try regex hotspots (URLs and file paths without filesystem match)
    Filter::HotSpot* spot = _filterChain->hotSpotAt(charLine, charColumn);
    if (spot && (spot->type() == Filter::HotSpot::Link || spot->type() == Filter::HotSpot::FilePath)) {
        _hoverFromSmartResolve = false;
        _hoverStartLine = spot->startLine();
        _hoverStartCol = spot->startColumn();
        _hoverEndLine = spot->endLine();
        _hoverEndCol = spot->endColumn();

        // Use a bounding rect for repaint region (underline drawn per-line in paintFilters)
        _mouseOverHotspotArea = QRegion();
        QRect bounds;
        bounds.setCoords(0,
                         _hoverStartLine*_fontHeight + _topBaseMargin,
                         _columns*_fontWidth + leftMargin,
                         (_hoverEndLine+1)*_fontHeight + _topBaseMargin);
        _mouseOverHotspotArea |= bounds;
        update(_mouseOverHotspotArea | previousArea);
        return static_cast<int>(spot->type());
    }

    // In remote mode, try non-filesystem-verified path extraction as last resort
    if (remoteMode) {
        QString pathText = extractPathTextBoundsAt(x, y, sl, sc, el, ec);
        if (!pathText.isEmpty()) {
            _hoverFromSmartResolve = true;
            _hoverStartLine = sl;
            _hoverStartCol = sc;
            _hoverEndLine = el;
            _hoverEndCol = ec;
            _mouseOverHotspotArea = QRegion();
            QRect bounds;
            bounds.setCoords(0,
                             sl*_fontHeight + _topBaseMargin,
                             _columns*_fontWidth + leftMargin,
                             (el+1)*_fontHeight + _topBaseMargin);
            _mouseOverHotspotArea |= bounds;
            update(_mouseOverHotspotArea | previousArea);
            return static_cast<int>(Filter::HotSpot::FilePath);
        }
    }

    _mouseOverHotspotArea = QRegion();
    _hoverFromSmartResolve = false;
    if (!previousArea.isEmpty())
        update(previousArea);
    return 0;
}

// The runs of columns [first, second) the hover underline covers on a line
// between _hoverStartLine and _hoverEndLine. Read by both the painted and the
// scene graph path, so the two underline the same cells.
QVector<QPair<int, int>> TerminalDisplay::hoverRunsOnLine(int line) const
{
    if (!_hoverLineRuns.isEmpty())
        return _hoverLineRuns.value(line);
    int startCol, endCol;
    hoverColumnsOnLine(line, startCol, endCol);
    return {{startCol, endCol}};
}

// The columns [startCol, endCol) on a line between _hoverStartLine and
// _hoverEndLine from the first to the last that the underline covers.
void TerminalDisplay::hoverColumnsOnLine(int line, int &startCol, int &endCol) const
{
    const int i = line - _hoverStartLine;
    if (i >= 0 && i < _hoverLineSpans.size()) {
        startCol = _hoverLineSpans.at(i).first;
        endCol = _hoverLineSpans.at(i).second;
        return;
    }
    startCol = (line == _hoverStartLine) ? _hoverStartCol : 0;
    endCol = (line == _hoverEndLine) ? _hoverEndCol : _columns;
}

void TerminalDisplay::clearHoverHotSpot()
{
    _modifierHighlight = false;
    _hoverFromSmartResolve = false;
    _hoverLineSpans.clear();
    _hoverLineRuns.clear();
    _rowEndCache.clear(); // the hover is over: keep nothing for the next one
    QRegion previousArea = _mouseOverHotspotArea;
    _mouseOverHotspotArea = QRegion();
    if (!previousArea.isEmpty())
        update(previousArea);
}

void TerminalDisplay::hideStaleMouse() const
{
    if (gs_deadSpot.x() > -1) // we already have a dead spot
        return;
    if (gs_futureDeadSpot.x() < 0) // that's not expected nor gonna end well
        return;
    if (!isUnderMouse()) // we don't care about the mouse
        return;
    if (QGuiApplication::focusWindow() && QGuiApplication::focusWindow() != window()) // some other app window has the focus
        return;
    if (_scrollBar->underMouse()) // the mouse is over the scrollbar
        return;
    gs_deadSpot = gs_futureDeadSpot;
    QApplication::setOverrideCursor(Qt::BlankCursor);
}

void TerminalDisplay::autoHideMouseAfter(int delay)
{
    if (delay > -1 && !_hideMouseTimer)
    {
        _hideMouseTimer = std::make_shared<QTimer>();
        _hideMouseTimer->setSingleShot(true);
    }
    if ((_mouseAutohideDelay < 0) == (delay < 0))
    {
        _mouseAutohideDelay = delay;
        return;
    }
    if (delay > -1)
        connect(_hideMouseTimer.get(), &QTimer::timeout, this, &TerminalDisplay::hideStaleMouse);
    else if (_hideMouseTimer)
        disconnect(_hideMouseTimer.get(), &QTimer::timeout, this, &TerminalDisplay::hideStaleMouse);
    _mouseAutohideDelay = delay;
}

void TerminalDisplay::mouseMoveEvent(QMouseEvent* ev)
{
  // unclutter
  if (_mouseAutohideDelay > -1) {
      if (gs_deadSpot.x() > -1 && (ev->pos() - gs_deadSpot).manhattanLength() > 8)
      {
        gs_deadSpot = QPoint(-1,-1);
        QApplication::restoreOverrideCursor();
      }
      gs_futureDeadSpot = ev->position().toPoint();
      Q_ASSERT(_hideMouseTimer);
      _hideMouseTimer->start(_mouseAutohideDelay);
  }

  int charLine = 0;
  int charColumn = 0;
  const int leftMargin = _leftMargin;

  getCharacterPosition(ev->position().toPoint(),charLine,charColumn);

  // handle filters
  // change link hot-spot appearance on mouse-over
  flushPendingFilters(); // consumer (hover): ensure hotspots are fresh
  Filter::HotSpot* spot = _filterChain->hotSpotAt(charLine,charColumn);
  if ( _modifierHighlight )
  {
    // updateHoverHotSpot() has set the area, and knows links the filter does not
  }
  else if ( spot && (spot->type() == Filter::HotSpot::Link || spot->type() == Filter::HotSpot::FilePath))
  {
    QRegion previousHotspotArea = _mouseOverHotspotArea;
    _mouseOverHotspotArea = QRegion();
    QRect r;
    if (spot->startLine()==spot->endLine()) {
        r.setCoords( spot->startColumn()*_fontWidth + leftMargin,
                     spot->startLine()*_fontHeight + _topBaseMargin,
                     spot->endColumn()*_fontWidth + leftMargin,
                     (spot->endLine()+1)*_fontHeight - 1 + _topBaseMargin );
        _mouseOverHotspotArea |= r;
    } else {
        r.setCoords( spot->startColumn()*_fontWidth + leftMargin,
                     spot->startLine()*_fontHeight + _topBaseMargin,
                     _columns*_fontWidth - 1 + leftMargin,
                     (spot->startLine()+1)*_fontHeight + _topBaseMargin );
        _mouseOverHotspotArea |= r;
        for ( int line = spot->startLine()+1 ; line < spot->endLine() ; line++ ) {
            r.setCoords( 0*_fontWidth + leftMargin,
                         line*_fontHeight + _topBaseMargin,
                         _columns*_fontWidth + leftMargin,
                         (line+1)*_fontHeight + _topBaseMargin );
            _mouseOverHotspotArea |= r;
        }
        r.setCoords( 0*_fontWidth + leftMargin,
                     spot->endLine()*_fontHeight + _topBaseMargin,
                     spot->endColumn()*_fontWidth + leftMargin,
                     (spot->endLine()+1)*_fontHeight + _topBaseMargin );
        _mouseOverHotspotArea |= r;
    }
    update( _mouseOverHotspotArea | previousHotspotArea );
  }
  else if ( !_mouseOverHotspotArea.isEmpty() )
  {
        update( _mouseOverHotspotArea );
        // set hotspot area to an invalid rectangle
        _mouseOverHotspotArea = QRegion();
  }

  // if the terminal is interested in mouse movements
  // then emit a mouse movement signal, unless the shift
  // key is being held down, which overrides this.
  if (!_mouseMarks && !(ev->modifiers() & Qt::ShiftModifier))
  {
    int button = 3;
    if (ev->buttons() & Qt::LeftButton)
        button = 0;
    if (ev->buttons() & Qt::MiddleButton)
        button = 1;
    if (ev->buttons() & Qt::RightButton)
        button = 2;

    const int reportColumn = charColumn + 1;
    const int reportLine   = charLine + 1 + _scrollBar->value() - _scrollBar->maximum();

    // Coalesce buttonless motion to cell granularity. The mouse moves at the
    // device's sample rate (hundreds of events/sec, sub-cell), but a motion
    // report only carries a cell; emitting one per pixel-level move floods the
    // PTY with identical sequences and congests the input round-trip (visible
    // as scroll/drag jank under mouse modes 1002/1003). Suppress the report
    // when the cell is unchanged from the last reported one. Button-down moves
    // (drags) are still coalesced the same way — selection extension below
    // does not depend on this signal. (The cell is reset on press/release so a
    // click always re-reports its starting cell.)
    const QPoint reportCell(reportColumn, reportLine);
    if (reportCell == _lastMouseMoveCell)
        return;
    _lastMouseMoveCell = reportCell;

    emit mouseSignal( button, reportColumn, reportLine, 1 );

    return;
  }

  // for auto-hiding the cursor, we need mouseTracking
  if (ev->buttons() == Qt::NoButton ) return;

  if (dragInfo.state == diPending)
  {
    // we had a mouse down, but haven't confirmed a drag yet
    // if the mouse has moved sufficiently, we will confirm

//   int distance = KGlobalSettings::dndEventDelay();
   int distance = QApplication::startDragDistance();
   if ( ev->position().x() > dragInfo.start.x() + distance || ev->position().x() < dragInfo.start.x() - distance ||
        ev->position().y() > dragInfo.start.y() + distance || ev->position().y() < dragInfo.start.y() - distance)
   {
      // we've left the drag square, we can start a real drag operation now
      emit isBusySelecting(false); // Ok.. we can breath again.

       _screenWindow->clearSelection();
      doDrag();
    }
    return;
  }
  else if (dragInfo.state == diDragging)
  {
    // this isn't technically needed because mouseMoveEvent is suppressed during
    // Qt drag operations, replaced by dragMoveEvent
    return;
  }

  if (_actSel == 0) return;

 // don't extend selection while pasting
  if (ev->buttons() & Qt::MiddleButton) return;

  extendSelection(ev->position().toPoint());
}

void TerminalDisplay::extendSelection( const QPoint& position )
{
  QPoint pos = position;

  if ( !_screenWindow )
      return;

  if (_panRange > 0)
      updateSelectionPan(position);

  //if ( !contentsRect().contains(ev->pos()) ) return;
  QPoint tL  = contentsRect().topLeft();
  int    tLx = tL.x();
  int    tLy = tL.y();
  int    scroll = _scrollBar->value();

  // we're in the process of moving the mouse with the left button pressed
  // the mouse cursor will kept caught within the bounds of the text in
  // this widget.

  int linesBeyondWidget = 0;

  QRect textBounds(tLx + _leftMargin,
                     tLy + _topMargin,
                   _usedColumns*_fontWidth-1,
                   _usedLines*_fontHeight-1);

  // Adjust position within text area bounds.
  QPoint oldpos = pos;

  pos.setX( qBound(textBounds.left(),pos.x(),textBounds.right()) );
  pos.setY( qBound(textBounds.top(),pos.y(),textBounds.bottom()) );

  if ( oldpos.y() > textBounds.bottom() )
  {
      linesBeyondWidget = (oldpos.y()-textBounds.bottom()) / _fontHeight;
    _scrollBar->setValue(_scrollBar->value()+linesBeyondWidget+1); // scrollforward
  }
  if ( oldpos.y() < textBounds.top() )
  {
      linesBeyondWidget = (textBounds.top()-oldpos.y()) / _fontHeight;
    _scrollBar->setValue(_scrollBar->value()-linesBeyondWidget-1); // history
  }

  int charColumn = 0;
  int charLine = 0;
  getCharacterPosition(pos,charLine,charColumn);

  QPoint here = QPoint(charColumn,charLine); //QPoint((pos.x()-tLx-_leftMargin+(_fontWidth/2))/_fontWidth,(pos.y()-tLy-_topMargin)/_fontHeight);
  QPoint ohere;
  QPoint _iPntSelCorr = _iPntSel;
  _iPntSelCorr.ry() -= _scrollBar->value();
  QPoint _pntSelCorr = _pntSel;
  _pntSelCorr.ry() -= _scrollBar->value();
  bool swapping = false;

  if ( _wordSelectionMode )
  {
    // Extend to word boundaries
    int i;
    QChar selClass;

    bool left_not_right = ( here.y() < _iPntSelCorr.y() ||
       ( here.y() == _iPntSelCorr.y() && here.x() < _iPntSelCorr.x() ) );
    bool old_left_not_right = ( _pntSelCorr.y() < _iPntSelCorr.y() ||
       ( _pntSelCorr.y() == _iPntSelCorr.y() && _pntSelCorr.x() < _iPntSelCorr.x() ) );
    swapping = left_not_right != old_left_not_right;

    // Find left (left_not_right ? from here : from start)
    QPoint left = left_not_right ? here : _iPntSelCorr;
    i = loc(left.x(),left.y());
    if (i>=0 && i<=_imageSize) {
      selClass = charClass(_image[i]);
      while ( ((left.x()>0) || (left.y()>0 && (_lineProperties[left.y()-1] & LINE_WRAPPED) ))
                      && charClass(_image[i-1]) == selClass )
      { i--; if (left.x()>0) left.rx()--; else {left.rx()=_usedColumns-1; left.ry()--;} }
    }

    // Find left (left_not_right ? from start : from here)
    QPoint right = left_not_right ? _iPntSelCorr : here;
    i = loc(right.x(),right.y());
    if (i>=0 && i<=_imageSize) {
      selClass = charClass(_image[i]);
      while( ((right.x()<_usedColumns-1) || (right.y()<_usedLines-1 && (_lineProperties[right.y()] & LINE_WRAPPED) ))
                      && charClass(_image[i+1]) == selClass )
      { i++; if (right.x()<_usedColumns-1) right.rx()++; else {right.rx()=0; right.ry()++; } }
    }

    // Pick which is start (ohere) and which is extension (here)
    if ( left_not_right )
    {
      here = left; ohere = right;
    }
    else
    {
      here = right; ohere = left;
    }
    ohere.rx()++;
  }

  if ( _lineSelectionMode )
  {
    // Extend to complete line
    bool above_not_below = ( here.y() < _iPntSelCorr.y() );

    QPoint above = above_not_below ? here : _iPntSelCorr;
    QPoint below = above_not_below ? _iPntSelCorr : here;

    while (above.y()>0 && (_lineProperties[above.y()-1] & LINE_WRAPPED) )
      above.ry()--;
    while (below.y()<_usedLines-1 && (_lineProperties[below.y()] & LINE_WRAPPED) )
      below.ry()++;

    above.setX(0);
    below.setX(_usedColumns-1);

    // Pick which is start (ohere) and which is extension (here)
    if ( above_not_below )
    {
      here = above; ohere = below;
    }
    else
    {
      here = below; ohere = above;
    }

    QPoint newSelBegin = QPoint( ohere.x(), ohere.y() );
    swapping = !(_tripleSelBegin==newSelBegin);
    _tripleSelBegin = newSelBegin;

    ohere.rx()++;
  }

  int offset = 0;
  if ( !_wordSelectionMode && !_lineSelectionMode )
  {
    int i;
    QChar selClass;

    bool left_not_right = ( here.y() < _iPntSelCorr.y() ||
       ( here.y() == _iPntSelCorr.y() && here.x() < _iPntSelCorr.x() ) );
    bool old_left_not_right = ( _pntSelCorr.y() < _iPntSelCorr.y() ||
       ( _pntSelCorr.y() == _iPntSelCorr.y() && _pntSelCorr.x() < _iPntSelCorr.x() ) );
    swapping = left_not_right != old_left_not_right;

    // Find left (left_not_right ? from here : from start)
    QPoint left = left_not_right ? here : _iPntSelCorr;

    // Find left (left_not_right ? from start : from here)
    QPoint right = left_not_right ? _iPntSelCorr : here;
    if ( right.x() > 0 && !_columnSelectionMode )
    {
      i = loc(right.x(),right.y());
      if (i>=0 && i<=_imageSize) {
        selClass = charClass(_image[i-1]);
       /* if (selClass == ' ')
        {
          while ( right.x() < _usedColumns-1 && charClass(_image[i+1]) == selClass && (right.y()<_usedLines-1) &&
                          !(_lineProperties[right.y()] & LINE_WRAPPED))
          { i++; right.rx()++; }
          if (right.x() < _usedColumns-1)
            right = left_not_right ? _iPntSelCorr : here;
          else
            right.rx()++;  // will be balanced later because of offset=-1;
        }*/
      }
    }

    // Pick which is start (ohere) and which is extension (here)
    if ( left_not_right )
    {
      here = left; ohere = right; offset = 0;
    }
    else
    {
      here = right; ohere = left; offset = -1;
    }
  }

  if ((here == _pntSelCorr) && (scroll == _scrollBar->value())) return; // not moved

  if (here == ohere) return; // It's not left, it's not right.

  // From its start again, too, where a program wrote over it meanwhile.
  if ( _actSel < 2 || swapping || !_screenWindow->screen()->isSelectionValid() )
  {
    if ( _columnSelectionMode && !_lineSelectionMode && !_wordSelectionMode )
    {
        _screenWindow->setSelectionStart( ohere.x() , ohere.y() , true );
    }
    else
    {
        _screenWindow->setSelectionStart( ohere.x()-1-offset , ohere.y() , false );
    }

  }

  _actSel = 2; // within selection
  _pntSel = here;
  _pntSel.ry() += _scrollBar->value();

  if ( _columnSelectionMode && !_lineSelectionMode && !_wordSelectionMode )
  {
     _screenWindow->setSelectionEnd( here.x() , here.y() );
  }
  else
  {
     _screenWindow->setSelectionEnd( here.x()+offset , here.y() );
  }

}

void TerminalDisplay::mouseReleaseEvent(QMouseEvent* ev)
{
    if ( !_screenWindow )
        return;

    // Reset the motion-coalescing baseline so post-release buttonless motion
    // (mode 1003) re-reports its first cell rather than being suppressed
    // against the cell the drag ended on.
    _lastMouseMoveCell = QPoint(-1, -1);

    if (_selectionPanTimer)
        _selectionPanTimer->stop();

    int charLine;
    int charColumn;
    getCharacterPosition(ev->pos(),charLine,charColumn);

  if ( ev->button() == Qt::LeftButton)
  {
    emit isBusySelecting(false);
    if(dragInfo.state == diPending)
    {
      // We had a drag event pending but never confirmed.  Kill selection
       _screenWindow->clearSelection();
      //emit clearSelectionSignal();
    }
    else
    {
      if ( _actSel > 1 )
      {
          setSelection(  _screenWindow->selectedText(_preserveLineBreaks)  );
      }

      _actSel = 0;

      //FIXME: emits a release event even if the mouse is
      //       outside the range. The procedure used in `mouseMoveEvent'
      //       applies here, too.

      if (!_mouseMarks && !(ev->modifiers() & Qt::ShiftModifier))
        emit mouseSignal( 0,
                        charColumn + 1,
                        charLine + 1 +_scrollBar->value() -_scrollBar->maximum() , 2);
    }
    dragInfo.state = diNone;
  }


  if ( !_mouseMarks &&
       ((ev->button() == Qt::RightButton && !(ev->modifiers() & Qt::ShiftModifier))
                        || ev->button() == Qt::MiddleButton) )
  {
    emit mouseSignal( ev->button() == Qt::MiddleButton ? 1 : 2,
                      charColumn + 1,
                      charLine + 1 +_scrollBar->value() -_scrollBar->maximum() ,
                      2);
  }
}

void TerminalDisplay::getCharacterPosition(const QPointF& widgetPoint,int& line,int& column) const
{
    line = (widgetPoint.y()-contentsRect().top()-_topMargin) / _fontHeight;
    if (line < 0)
        line = 0;
    if (line >= _usedLines)
        line = _usedLines - 1;

    qreal widgetX = widgetPoint.x();
    // Beside the item is the cell at its edge, as it is when all of them fit,
    // and not one panned out of view.
    if (_panRange > 0)
        widgetX = qBound(qreal(contentsRect().left()), widgetX, qreal(contentsRect().right()));

    int x = widgetX + _fontWidth / 2 - contentsRect().left() - _leftMargin;
    if ( _fixedFont )
        column = x / _fontWidth;
    else
    {
        column = 0;
        while(column + 1 < _usedColumns && x > textWidth(0, column + 1, line))
            column++;
    }

    if ( column < 0 )
        column = 0;

    // the column value returned can be equal to _usedColumns, which
    // is the position just after the last character displayed in a line.
    //
    // this is required so that the user can select characters in the right-most
    // column (or left-most for right-to-left input)
    if ( column > _usedColumns )
        column = _usedColumns;
}

void TerminalDisplay::updateFilters()
{
    if ( !_screenWindow )
        return;

    processFilters();
}

void TerminalDisplay::updateLineProperties()
{
    if ( !_screenWindow )
        return;

    _lineProperties = _screenWindow->getLineProperties();
}

void TerminalDisplay::mouseDoubleClickEvent(QMouseEvent* ev)
{
  if ( ev->button() != Qt::LeftButton) return;
  if ( !_screenWindow ) return;

  int charLine = 0;
  int charColumn = 0;

  getCharacterPosition(ev->pos(),charLine,charColumn);

  QPoint pos(charColumn,charLine);

  // pass on double click as two clicks.
  if (!_mouseMarks && !(ev->modifiers() & Qt::ShiftModifier))
  {
    // Send just _ONE_ click event, since the first click of the double click
    // was already sent by the click handler
    emit mouseSignal( 0,
                      pos.x()+1,
                      pos.y()+1 +_scrollBar->value() -_scrollBar->maximum(),
                      0 ); // left button
    return;
  }

  _screenWindow->clearSelection();
  QPoint bgnSel = pos;
  QPoint endSel = pos;
  int i = loc(bgnSel.x(),bgnSel.y());
  _iPntSel = bgnSel;
  _iPntSel.ry() += _scrollBar->value();

  _wordSelectionMode = true;

  // find word boundaries...
  QChar selClass = charClass(_image[i]);
  {
     // find the start of the word
     int x = bgnSel.x();
     while ( ((x>0) || (bgnSel.y()>0 && (_lineProperties[bgnSel.y()-1] & LINE_WRAPPED) ))
                     && charClass(_image[i-1]) == selClass )
     {
       i--;
       if (x>0)
           x--;
       else
       {
           x=_usedColumns-1;
           bgnSel.ry()--;
       }
     }

     bgnSel.setX(x);
     _screenWindow->setSelectionStart( bgnSel.x() , bgnSel.y() , false );

     // find the end of the word
     i = loc( endSel.x(), endSel.y() );
     x = endSel.x();
     while( ((x<_usedColumns-1) || (endSel.y()<_usedLines-1 && (_lineProperties[endSel.y()] & LINE_WRAPPED) ))
                     && charClass(_image[i+1]) == selClass )
     {
         i++;
         if (x<_usedColumns-1)
             x++;
         else
         {
             x=0;
             endSel.ry()++;
         }
     }

     endSel.setX(x);

     // In word selection mode don't select @ (64) if at end of word.
     if (QChar(_image[i].character) == QLatin1Char('@') &&
         endSel.x() - bgnSel.x() > 0 &&
         (_image[i].rendition & RE_EXTENDED_CHAR) == 0)
     {
       endSel.setX( x - 1 );
     }

     _actSel = 2; // within selection

     _screenWindow->setSelectionEnd( endSel.x() , endSel.y() );

     setSelection( _screenWindow->selectedText(_preserveLineBreaks) );
   }

  _possibleTripleClick=true;

  QTimer::singleShot(QApplication::doubleClickInterval(),this,
                     SLOT(tripleClickTimeout()));
}

void TerminalDisplay::wheelEvent( QWheelEvent* ev )
{
  if (ev->angleDelta().y() == 0)
    return;

  // if the terminal program is not interested mouse events
  // then send the event to the scrollbar if the slider has room to move
  // or otherwise send simulated up / down key presses to the terminal program
  // for the benefit of programs such as 'less'
  if ( _mouseMarks )
  {
    bool canScroll = _scrollBar->maximum() > 0;
      if (canScroll)
        _scrollBar->handleEvent(ev);
    else
    {
        // assume that each Up / Down key event will cause the terminal application
        // to scroll by one line.
        //
        // to get a reasonable scrolling speed, scroll by one line for every 5 degrees
        // of mouse wheel rotation.  Mouse wheels typically move in steps of 15 degrees,
        // giving a scroll of 3 lines
        int key = ev->angleDelta().y() > 0 ? Qt::Key_Up : Qt::Key_Down;

        // QWheelEvent::angleDelta().y() gives rotation in eighths of a degree
        int wheelDegrees = ev->angleDelta().y() / 8;
        int linesToScroll = abs(wheelDegrees) / 5;

        QKeyEvent keyScrollEvent(QEvent::KeyPress,key,Qt::NoModifier);

        for (int i=0;i<linesToScroll;i++)
            emit keyPressedSignal(&keyScrollEvent, false);
    }
  }
  else
  {
    // terminal program wants notification of mouse activity

    int charLine;
    int charColumn;
    getCharacterPosition( ev->position() , charLine , charColumn );

    emit mouseSignal( ev->angleDelta().y() > 0 ? 4 : 5,
                      charColumn + 1,
                      charLine + 1 +_scrollBar->value() -_scrollBar->maximum() ,
                      0);
  }
}

void TerminalDisplay::tripleClickTimeout()
{
  _possibleTripleClick=false;
}

void TerminalDisplay::mouseTripleClickEvent(QMouseEvent* ev)
{
  if ( !_screenWindow ) return;

  int charLine;
  int charColumn;
  getCharacterPosition(ev->pos(),charLine,charColumn);
  _iPntSel = QPoint(charColumn,charLine);

  _screenWindow->clearSelection();

  _lineSelectionMode = true;
  _wordSelectionMode = false;

  _actSel = 2; // within selection
  emit isBusySelecting(true); // Keep it steady...

  while (_iPntSel.y()>0 && (_lineProperties[_iPntSel.y()-1] & LINE_WRAPPED) )
    _iPntSel.ry()--;

  if (_tripleClickMode == SelectForwardsFromCursor) {
    // find word boundary start
    int i = loc(_iPntSel.x(),_iPntSel.y());
    QChar selClass = charClass(_image[i]);
    int x = _iPntSel.x();

    while ( ((x>0) ||
             (_iPntSel.y()>0 && (_lineProperties[_iPntSel.y()-1] & LINE_WRAPPED) )
            )
            && charClass(_image[i-1]) == selClass )
    {
        i--;
        if (x>0)
            x--;
        else
        {
            x=_columns-1;
            _iPntSel.ry()--;
        }
    }

    _screenWindow->setSelectionStart( x , _iPntSel.y() , false );
    _tripleSelBegin = QPoint( x, _iPntSel.y() );
  }
  else if (_tripleClickMode == SelectWholeLine) {
    _screenWindow->setSelectionStart( 0 , _iPntSel.y() , false );
    _tripleSelBegin = QPoint( 0, _iPntSel.y() );
  }

  while (_iPntSel.y()<_lines-1 && (_lineProperties[_iPntSel.y()] & LINE_WRAPPED) )
    _iPntSel.ry()++;

  _screenWindow->setSelectionEnd( _columns - 1 , _iPntSel.y() );

  setSelection(_screenWindow->selectedText(_preserveLineBreaks));

  _iPntSel.ry() += _scrollBar->value();
}


bool TerminalDisplay::focusNextPrevChild( bool next )
{
  if (next)
    return false; // This disables changing the active part in konqueror
                  // when pressing Tab
  return false;
  //return QWidget::focusNextPrevChild( next );
}


QChar TerminalDisplay::charClass(const Character &ch) const
{
    if (ch.rendition & RE_EXTENDED_CHAR)
    {
        ushort extendedCharLength = 0;
        const uint* chars = ExtendedCharTable::instance.lookupExtendedChar(ch.character, extendedCharLength);
        if (chars && extendedCharLength > 0)
        {
            std::wstring str;
            for (ushort nchar = 0; nchar < extendedCharLength; nchar++)
            {
                str.push_back(chars[nchar]);
            }
            const QString s = QString::fromStdWString(str);
            if (_wordCharacters.contains(s, Qt::CaseInsensitive))
                return QLatin1Char('a');
            bool allLetterOrNumber = true;
            for (int i = 0; allLetterOrNumber && i < s.size(); ++i)
                allLetterOrNumber = s.at(i).isLetterOrNumber();
            return allLetterOrNumber ? QLatin1Char('a') : s.at(0);
        }
        return QChar(0);
    }
    else
    {
        const QChar qch(ch.character);
        if (qch.isSpace())
            return QLatin1Char(' ');
        if (qch.isLetterOrNumber() || _wordCharacters.contains(qch, Qt::CaseInsensitive ))
            return QLatin1Char('a');
        return qch;
    }
}

void TerminalDisplay::setWordCharacters(const QString& wc)
{
    _wordCharacters = wc;
}

void TerminalDisplay::setUsesMouse(bool on)
{
    if (_mouseMarks != on) {
        _mouseMarks = on;
        setCursor( _mouseMarks ? Qt::IBeamCursor : Qt::ArrowCursor );
        emit usesMouseChanged();
    }
}
bool TerminalDisplay::usesMouse() const
{
    return _mouseMarks;
}

void TerminalDisplay::setBracketedPasteMode(bool on)
{
    _bracketedPasteMode = on;
}
bool TerminalDisplay::bracketedPasteMode() const
{
    return _bracketedPasteMode;
}

void TerminalDisplay::setAlternateScreen(bool on)
{
    _alternateScreen = on;
    // Clear keyboard selection when switching screens
    if (_kbSelActive) {
        _kbSelActive = false;
        if (_screenWindow)
            _screenWindow->clearSelection();
    }
}

bool TerminalDisplay::alternateScreen() const
{
    return _alternateScreen;
}

/* ------------------------------------------------------------------------- */
/*                                                                           */
/*                               Clipboard                                   */
/*                                                                           */
/* ------------------------------------------------------------------------- */

#undef KeyPress

void TerminalDisplay::emitSelection(bool useXselection,bool appendReturn)
{
  if ( !_screenWindow )
      return;

  // Paste Clipboard by simulating keypress events
  QString text = QApplication::clipboard()->text(useXselection ? QClipboard::Selection :
                                                                 QClipboard::Clipboard);
  // Of the control characters only tabs and line breaks are text. The others
  // act as keys, and an ESC[201~ would end the bracketed paste before its
  // time: what comes after it would run.
  text.removeIf([](QChar c) {
      return c.category() == QChar::Other_Control && c != QLatin1Char('\t')
          && c != QLatin1Char('\r') && c != QLatin1Char('\n');
  });
  if ( ! text.isEmpty() )
  {
    text.replace(QLatin1String("\r\n"), QLatin1String("\n"));
    text.replace(QLatin1Char('\n'), QLatin1Char('\r'));

    if (_trimPastedTrailingNewlines) {
        static const QRegularExpression regexp{u"\\r+$"_s};
        text.replace(regexp, QString());
    }

    if (_confirmMultilinePaste && text.contains(QLatin1Char('\r'))) {
        if (!multilineConfirmation(text)) {
            return;
        }
    }

    bracketText(text);

    // appendReturn is intentionally handled _after_ enclosing texts with brackets as
    // that feature is used to allow execution of commands immediately after paste.
    // Ref: https://bugs.kde.org/show_bug.cgi?id=16179
    // Ref: https://github.com/KDE/konsole/commit/83d365f2ebfe2e659c1e857a2f5f247c556ab571
    if(appendReturn) {
        text.append(QLatin1Char('\r'));
    }

    followTyping(text);

    QKeyEvent e(QEvent::KeyPress, 0, Qt::NoModifier, text);
    emit keyPressedSignal(&e, true); // expose as a big fat keypress event

    _screenWindow->clearSelection();

    switch(mMotionAfterPasting)
    {
    case MoveStartScreenWindow:
        // Temporarily stop tracking output, or pasting contents triggers
        // ScreenWindow::notifyOutputChanged() and the latter scrolls the
        // terminal to the last line. It will be re-enabled when needed
        // (e.g., scrolling to the last line).
        _screenWindow->setTrackOutput(false);
        _screenWindow->scrollTo(0);
        break;
    case MoveEndScreenWindow:
        scrollToEnd();
        break;
    case NoMoveScreenWindow:
        break;
    }
  }
}

void TerminalDisplay::bracketText(QString& text) const
{
    if (bracketedPasteMode() && !_disabledBracketedPasteMode)
    {
        text.prepend(QLatin1String("\033[200~"));
        text.append(QLatin1String("\033[201~"));
    }
}

bool TerminalDisplay::multilineConfirmation(const QString& text)
{
    QMessageBox confirmation;
    confirmation.setWindowTitle(tr("Paste multiline text"));
    confirmation.setText(tr("Are you sure you want to paste this text?"));
    confirmation.setDetailedText(text);
    confirmation.setStandardButtons(QMessageBox::Yes | QMessageBox::No);
    // Click "Show details..." to show those by default
    const auto buttons = confirmation.buttons();
    for( QAbstractButton * btn : buttons ) {
        if (confirmation.buttonRole(btn) == QMessageBox::ActionRole && btn->text() == QMessageBox::tr("Show Details...")) {
            Q_EMIT btn->clicked();
            break;
        }
    }
    confirmation.setDefaultButton(QMessageBox::Yes);
    confirmation.exec();
    if (confirmation.standardButton(confirmation.clickedButton()) != QMessageBox::Yes) {
        return false;
    }
    return true;
}

void TerminalDisplay::setSelection(const QString& t)
{
    if (QApplication::clipboard()->supportsSelection())
    {
        QApplication::clipboard()->setText(t, QClipboard::Selection);
    }
}

void TerminalDisplay::copyClipboard()
{
  if ( !_screenWindow )
      return;

  QString text = _screenWindow->selectedText(_preserveLineBreaks);
  if (!text.isEmpty())
    QApplication::clipboard()->setText(text);
}

void TerminalDisplay::pasteClipboard()
{
  emitSelection(false,false);
}

void TerminalDisplay::pasteSelection()
{
  emitSelection(true,false);
}


void TerminalDisplay::setConfirmMultilinePaste(bool confirmMultilinePaste) {
    _confirmMultilinePaste = confirmMultilinePaste;
}

void TerminalDisplay::setTrimPastedTrailingNewlines(bool trimPastedTrailingNewlines) {
    _trimPastedTrailingNewlines = trimPastedTrailingNewlines;
}

/* ------------------------------------------------------------------------- */
/*                                                                           */
/*                                Keyboard                                   */
/*                                                                           */
/* ------------------------------------------------------------------------- */

void TerminalDisplay::setFlowControlWarningEnabled( bool enable )
{
    _flowControlWarningEnabled = enable;

    // if the dialog is currently visible and the flow control warning has
    // been disabled then hide the dialog
    if (!enable)
        outputSuspended(false);
}

void TerminalDisplay::setMotionAfterPasting(MotionAfterPasting action)
{
    mMotionAfterPasting = action;
}

int TerminalDisplay::motionAfterPasting()
{
    return mMotionAfterPasting;
}

void TerminalDisplay::keyPressEvent( QKeyEvent* event )
{
    // On macOS, let Cmd+key events propagate to the native menu bar so that
    // shortcuts like Cmd+Q (quit), Cmd+W (close), Cmd+N (new window) etc.
    // are handled by the application menus rather than swallowed by the terminal.
    // Note: AA_MacDontSwapCtrlAndMeta is true, so physical Cmd = MetaModifier.
    if (event->modifiers() & Qt::MetaModifier) {
        event->ignore();
        return;
    }

    const int key = event->key();
    const Qt::KeyboardModifiers mods = event->modifiers();

    // --- Shift+Arrow text selection (normal screen only) ---
    // In alternate screen (vim, less, etc.), Shift+Arrow passes through to
    // the application as escape sequences via the keytab (+AppScreen entries).
    // Mask out KeypadModifier — macOS sets it on arrow keys
    const bool shiftOnly = ((mods & ~Qt::KeypadModifier) == Qt::ShiftModifier);
    const bool isArrow = (key == Qt::Key_Left || key == Qt::Key_Right ||
                          key == Qt::Key_Up   || key == Qt::Key_Down);

    if (shiftOnly && isArrow && _screenWindow && !_alternateScreen) {
        if (!_kbSelActive) {
            _kbSelAnchor = _screenWindow->cursorPosition();
            _kbSelEnd = _kbSelAnchor;
            _kbSelActive = true;

            // Detect prompt boundary: scan for the first prompt-ending
            // character on the anchor line, then place the limit right
            // after it (skipping an optional trailing space).
            static const wchar_t kPromptChars[] = { '$', '%', '#', '>', ']' };
            _kbSelLeftLimit = 0;
            if (_image) {
                int anchorLine = _kbSelAnchor.y();
                int anchorX = _kbSelAnchor.x();
                for (int x = 0; x < anchorX; x++) {
                    wchar_t ch = _image[loc(x, anchorLine)].character;
                    bool isPromptChar = false;
                    for (wchar_t pc : kPromptChars)
                        if (ch == pc) { isPromptChar = true; break; }
                    if (isPromptChar) {
                        int boundary = x + 1;
                        if (boundary < anchorX &&
                            _image[loc(boundary, anchorLine)].character == ' ')
                            boundary++;
                        _kbSelLeftLimit = boundary;
                        break;
                    }
                }
            }
        }

        const int cols = _screenWindow->windowColumns();
        const int lines = _screenWindow->windowLines();

        QPoint newEnd = _kbSelEnd;

        // Left limit: prompt boundary on anchor line, column 0 elsewhere
        int leftLimit = (newEnd.y() == _kbSelAnchor.y()) ? _kbSelLeftLimit : 0;
        if (key == Qt::Key_Right) {
            if (newEnd.x() < cols - 1)
                newEnd.rx()++;
        } else if (key == Qt::Key_Left) {
            if (newEnd.x() > leftLimit)
                newEnd.rx()--;
        } else if (key == Qt::Key_Up) {
            if (newEnd.y() > 0)
                newEnd.ry()--;
        } else if (key == Qt::Key_Down) {
            if (newEnd.y() < lines - 1)
                newEnd.ry()++;
        }

        _kbSelEnd = newEnd;

        // Order start/end for the selection API (start before end in reading order)
        QPoint selStart, selEnd;
        if (_kbSelAnchor.y() < _kbSelEnd.y() ||
            (_kbSelAnchor.y() == _kbSelEnd.y() && _kbSelAnchor.x() <= _kbSelEnd.x())) {
            selStart = _kbSelAnchor;
            selEnd = _kbSelEnd;
        } else {
            selStart = _kbSelEnd;
            selEnd = _kbSelAnchor;
        }

        _screenWindow->setSelectionStart(selStart.x(), selStart.y(), false);
        _screenWindow->setSelectionEnd(selEnd.x(), selEnd.y());

        if (_panRange > 0)
            panToColumns(_kbSelEnd.x(), _kbSelEnd.x());

        event->accept();
        return;
    }

    // --- Option+Up/Down: scroll scrollback (replaces old Shift+Up/Down) ---
    if (((mods & ~Qt::KeypadModifier) == Qt::AltModifier) &&
        (key == Qt::Key_Up || key == Qt::Key_Down) && _screenWindow) {
        int delta = (key == Qt::Key_Down) ? 1 : -1;
        _screenWindow->scrollBy(ScreenWindow::ScrollLines, delta);
        _screenWindow->setTrackOutput(_screenWindow->atEndOfOutput());
        emit _screenWindow->outputChanged();
        event->accept();
        return;
    }

    // --- Any non-Shift-Arrow key clears keyboard selection ---
    if (_kbSelActive) {
        _kbSelActive = false;
        if (_screenWindow)
            _screenWindow->clearSelection();
    }

    _actSel=0; // Key stroke implies a screen update, so TerminalDisplay won't
              // know where the current selection is.

    if (_hasBlinkingCursor)
    {
      // see TerminalDisplay::setBlinkingCursor
      _blinkCursorTimer->start(std::max(QApplication::cursorFlashTime(), 1000) / 2);
      if (_cursorBlinking)
        blinkCursorEvent();
      else
        _cursorBlinking = false;
    }

    // A modifier pressed on its own types nothing: Shift is also how the wheel
    // pans.
    if (key != Qt::Key_Shift && key != Qt::Key_Control && key != Qt::Key_Alt
        && key != Qt::Key_AltGr && key != Qt::Key_Meta && key != Qt::Key_CapsLock)
        followTyping(event->text());

    emit keyPressedSignal(event, false);

    event->accept();
}

void TerminalDisplay::inputMethodEvent( QInputMethodEvent* event )
{
    QKeyEvent keyEvent(QEvent::KeyPress,0,Qt::NoModifier,event->commitString());
    emit keyPressedSignal(&keyEvent, false);

    _inputMethodData.preeditString = event->preeditString().toStdWString();
    // Both are empty when the input method is only reset, as it is when the
    // focus leaves.
    if (!event->commitString().isEmpty() || !event->preeditString().isEmpty())
        followTyping(event->commitString());
    update(preeditRect() | _inputMethodData.previousPreeditRect);

    event->accept();
}

void TerminalDisplay::inputMethodQuery(QInputMethodQueryEvent *event)
{
    event->setValue(Qt::ImEnabled, true);
    event->setValue(Qt::ImHints, QVariant(Qt::ImhNoPredictiveText |  Qt::ImhNoAutoUppercase));
    // QInputMethod::cursorRectangle(), where the platform places the candidate
    // window, asks through this event. event() handles it here, so
    // QQuickItem::event() never answers it from inputMethodQuery(query) and the
    // rectangle stayed empty; answer the cursor rectangle here.
    if (event->queries() & Qt::ImCursorRectangle)
        event->setValue(Qt::ImCursorRectangle, inputMethodQuery(Qt::ImCursorRectangle));
    event->accept();
}

QVariant TerminalDisplay::inputMethodQuery( Qt::InputMethodQuery query ) const
{
    // The cell the cursor is drawn in, so the rectangle and the line read below
    // are the cursor's also when the window is not at the bottom.
    const QPoint cursorPos = cursorCell();
    switch ( query )
    {
        case Qt::ImCursorRectangle:
                return imageToWidget(QRect(cursorPos.x(),cursorPos.y(),1,1));
            break;
        case Qt::ImFont:
                return font();
            break;
        case Qt::ImCursorPosition:
                // return the cursor position within the current line
                return cursorPos.x();
            break;
        case Qt::ImSurroundingText:
            {
                // return the text from the current line
                QString lineText;
                // The screen row cursorCell() falls back to is not sure to be
                // a row of the image; read nothing then.
                if (!_image || cursorPos.y() < 0 || cursorPos.y() >= _usedLines)
                    return lineText;
                QTextStream stream(&lineText);
                PlainTextDecoder decoder;
                decoder.begin(&stream);
                decoder.decodeLine(&_image[loc(0,cursorPos.y())],_usedColumns,0);
                decoder.end();
                return lineText;
            }
            break;
        case Qt::ImCurrentSelection:
                return QString();
            break;
        default:
            break;
    }

    return QVariant();
}

bool TerminalDisplay::handleShortcutOverrideEvent(QKeyEvent* keyEvent)
{
    int modifiers = keyEvent->modifiers();

    //  When a possible shortcut combination is pressed,
    //  emit the overrideShortcutCheck() signal to allow the host
    //  to decide whether the terminal should override it or not.
    if (modifiers != Qt::NoModifier)
    {
        int modifierCount = 0;
        unsigned int currentModifier = Qt::ShiftModifier;

        while (currentModifier <= Qt::KeypadModifier)
        {
            if (modifiers & currentModifier)
                modifierCount++;
            currentModifier <<= 1;
        }
        if (modifierCount < 2)
        {
            bool override = false;
            emit overrideShortcutCheck(keyEvent,override);
            if (override)
            {
                keyEvent->accept();
                return true;
            }
        }
    }

    // Override any of the following shortcuts because
    // they are needed by the terminal
    int keyCode = keyEvent->key() | modifiers;
    switch ( keyCode )
    {
      // list is taken from the QLineEdit::event() code
      case Qt::Key_Tab:
      case Qt::Key_Delete:
      case Qt::Key_Home:
      case Qt::Key_End:
      case Qt::Key_Backspace:
      case Qt::Key_Left:
      case Qt::Key_Right:
      case Qt::Key_Left  | (int)Qt::ShiftModifier:
      case Qt::Key_Right | (int)Qt::ShiftModifier:
      case Qt::Key_Up    | (int)Qt::ShiftModifier:
      case Qt::Key_Down  | (int)Qt::ShiftModifier:
      case Qt::Key_Escape:
        keyEvent->accept();
        return true;
    }
    return false;
}

bool TerminalDisplay::event(QEvent* event)
{
  bool eventHandled = false;
  switch (event->type())
  {
    case QEvent::ShortcutOverride:
        eventHandled = handleShortcutOverrideEvent((QKeyEvent*)event);
        break;
    case QEvent::PaletteChange:
    case QEvent::ApplicationPaletteChange:
        _scrollBar->setPalette( QApplication::palette() );
        break;
    case QEvent::InputMethodQuery:
        inputMethodQuery(static_cast<QInputMethodQueryEvent *>(event));
        eventHandled = true;
        break;
    default:
        break;
  }
  return eventHandled ? true : QQuickItem::event(event);
}

void TerminalDisplay::setBellMode(int mode)
{
  _bellMode=mode;
}

void TerminalDisplay::enableBell()
{
    _allowBell = true;
}

void TerminalDisplay::bell(const QString& message)
{
  if (_bellMode==NoBell) return;

  //limit the rate at which bells can occur
  //...mainly for sound effects where rapid bells in sequence
  //produce a horrible noise
  if ( _allowBell )
  {
    _allowBell = false;
    QTimer::singleShot(500,this,SLOT(enableBell()));

    if (_bellMode==SystemBeepBell)
    {
        QApplication::beep();
    }
    else if (_bellMode==NotifyBell)
    {
        emit notifyBell(message);
    }
    else if (_bellMode==VisualBell)
    {
        swapColorTable();
        QTimer::singleShot(200,this,SLOT(swapColorTable()));
    }
  }
}

void TerminalDisplay::selectionChanged()
{
    emit copyAvailable(_screenWindow->selectedText(false).isEmpty() == false);
}

void TerminalDisplay::swapColorTable()
{
  ColorEntry color = _colorTable[1];
  _colorTable[1]=_colorTable[0];
  _colorTable[0]= color;
  _colorsInverted = !_colorsInverted;
  update();
}

void TerminalDisplay::clearImage()
{
  // We initialize _image[_imageSize] too. See makeImage()
  for (int i = 0; i <= _imageSize; i++)
  {
    _image[i].character = ' ';
    _image[i].foregroundColor = CharacterColor(COLOR_SPACE_DEFAULT,
                                               DEFAULT_FORE_COLOR);
    _image[i].backgroundColor = CharacterColor(COLOR_SPACE_DEFAULT,
                                               DEFAULT_BACK_COLOR);
    _image[i].rendition = DEFAULT_RENDITION;
    _image[i].link = 0;
  }
}

void TerminalDisplay::calcGeometry()
{
  _scrollBar->resize(_scrollBar->sizeHint().width(), contentsRect().height());
  int scrollBarWidth = _scrollBar->isTransient()
                       ? 0 : _scrollBar->width();
  switch(_scrollbarLocation)
  {
    case QTermWidget::NoScrollBar :
     _leftMargin = _leftBaseMargin;
     _contentWidth = contentsRect().width() - 2 * _leftBaseMargin;
     break;
    case QTermWidget::ScrollBarLeft :
     _leftMargin = _leftBaseMargin + scrollBarWidth;
     _contentWidth = contentsRect().width() - 2 * _leftBaseMargin - scrollBarWidth;
     _scrollBar->move(contentsRect().topLeft());
     break;
    case QTermWidget::ScrollBarRight:
     _leftMargin = _leftBaseMargin;
     _contentWidth = contentsRect().width()  - 2 * _leftBaseMargin - scrollBarWidth;
     _scrollBar->move(contentsRect().topRight() - QPoint(_scrollBar->width()-1, 0));
     break;
  }

  _topMargin = _topBaseMargin;
  _contentHeight = contentsRect().height() - 2 * _topBaseMargin + /* mysterious */ 1;

  if (!_isFixedSize)
  {
     // ensure that display is always at least one column wide
     _columns = qMax(1,_contentWidth / _fontWidth);

     // One column is an item that has no width yet, or none any more: kept as
     // it is, for Session to go on ignoring its size (updateTerminalSize()).
     const bool narrow = _columns > 1 && _columns < _minimumColumns;
     if (narrow)
         _columns = _minimumColumns;
     updatePanRange(narrow);

     _usedColumns = qMin(_usedColumns,_columns);

     // ensure that display is always at least one line high
     _lines = qMax(1,_contentHeight / _fontHeight);
     _usedLines = qMin(_usedLines,_lines);
  }
}

void TerminalDisplay::makeImage()
{
  calcGeometry();

  // confirm that array will be of non-zero size, since the painting code
  // assumes a non-zero array length
  Q_ASSERT( _lines > 0 && _columns > 0 );
  Q_ASSERT( _usedLines <= _lines && _usedColumns <= _columns );

  _imageSize=_lines*_columns;

  // We over-commit one character so that we can be more relaxed in dealing with
  // certain boundary conditions: _image[_imageSize] is a valid but unused position
  _image = new Character[_imageSize+1];

  clearImage();
}

// calculate the needed size, this must be synced with calcGeometry()
void TerminalDisplay::setSize(int columns, int lines)
{
  int scrollBarWidth = (_scrollBar->isHidden()
                        || _scrollBar->isTransient())
                       ? 0 : _scrollBar->sizeHint().width();
  int horizontalMargin = 2 * _leftBaseMargin;
  int verticalMargin = 2 * _topBaseMargin;

  QSize newSize = QSize( horizontalMargin + scrollBarWidth + (columns * _fontWidth)  ,
                 verticalMargin + (lines * _fontHeight)   );

  if ( newSize != size() )
  {
    _size = newSize;
    //updateGeometry();
    //TODO Manage geometry change

  }
}

void TerminalDisplay::setFixedSize(int cols, int lins)
{
  _isFixedSize = true;

  //ensure that display is at least one line by one column in size
  _columns = qMax(1,cols);
  _lines = qMax(1,lins);
  _usedColumns = qMin(_usedColumns,_columns);
  _usedLines = qMin(_usedLines,_lines);

  if (_image)
  {
     delete[] _image;
     makeImage();
  }
  setSize(cols, lins);
  //QWidget::setFixedSize(_size);
}

QSize TerminalDisplay::sizeHint() const
{
  return _size;
}


/* --------------------------------------------------------------------- */
/*                                                                       */
/* Drag & Drop                                                           */
/*                                                                       */
/* --------------------------------------------------------------------- */

void TerminalDisplay::dragEnterEvent(QDragEnterEvent* event)
{
  if (event->mimeData()->hasFormat(QLatin1String("text/plain")))
      event->acceptProposedAction();
  if (event->mimeData()->urls().count())
      event->acceptProposedAction();
}

void TerminalDisplay::dropEvent(QDropEvent* event)
{
  //KUrl::List urls = KUrl::List::fromMimeData(event->mimeData());
  QList<QUrl> urls = event->mimeData()->urls();

  QString dropText;
  if (!urls.isEmpty())
  {
      // TODO/FIXME: escape or quote pasted things if necessary...
      qDebug() << "TerminalDisplay: handling urls. It can be broken. Report any errors, please";
    for ( int i = 0 ; i < urls.count() ; i++ )
    {
        //KUrl url = KIO::NetAccess::mostLocalUrl( urls[i] , 0 );
        QUrl url = urls[i];

        QString urlText;

        if (url.isLocalFile())
            urlText = url.path();
        else
            urlText = url.toString();

        // in future it may be useful to be able to insert file names with drag-and-drop
        // without quoting them (this only affects paths with spaces in)
        //urlText = KShell::quoteArg(urlText);

        QChar q(QLatin1Char('\''));
        dropText += q + QString(urlText).replace(q, QLatin1String("'\\''")) + q;
        dropText += QLatin1Char(' ');
    }
  }
  else
  {
    dropText = event->mimeData()->text();

    dropText.replace(QLatin1String("\r\n"), QLatin1String("\n"));
    dropText.replace(QLatin1Char('\n'), QLatin1Char('\r'));
    if (_trimPastedTrailingNewlines)
    {
      static const QRegularExpression regexp{u"\\r+$"_s};
      dropText.replace(regexp, QString());
    }
    if (_confirmMultilinePaste && dropText.contains(QLatin1Char('\r')))
    {
      if (!multilineConfirmation(dropText))
      {
        return;
      }
    }
  }

  emit sendStringToEmu(dropText.toLocal8Bit().constData());
}

void TerminalDisplay::doDrag()
{
  dragInfo.state = diDragging;
  dragInfo.dragObject = new QDrag(this);
  QMimeData *mimeData = new QMimeData;
  mimeData->setText(QApplication::clipboard()->text(QClipboard::Selection));
  dragInfo.dragObject->setMimeData(mimeData);
  dragInfo.dragObject->exec(Qt::CopyAction);
  // Don't delete the QTextDrag object.  Qt will delete it when it's done with it.
}

void TerminalDisplay::outputSuspended(bool suspended)
{
    //create the label when this function is first called

//    if (!_outputSuspendedLabel)
//    {
//            //This label includes a link to an English language website
//            //describing the 'flow control' (Xon/Xoff) feature found in almost
//            //all terminal emulators.
//            //If there isn't a suitable article available in the target language the link
//            //can simply be removed.
//            _outputSuspendedLabel = new QLabel( tr("<qt>Output has been "
//                                                "<a href=\"http://en.wikipedia.org/wiki/Flow_control\">suspended</a>"
//                                                " by pressing Ctrl+S."
//                                               "  Press <b>Ctrl+Q</b> to resume.</qt>"),
//                                               this );

//            QPalette palette(_outputSuspendedLabel->palette());
//            //KColorScheme::adjustBackground(palette,KColorScheme::NeutralBackground);
//            _outputSuspendedLabel->setPalette(palette);
//            _outputSuspendedLabel->setAutoFillBackground(true);
//            _outputSuspendedLabel->setBackgroundRole(QPalette::Base);
//            _outputSuspendedLabel->setFont(QApplication::font());
//            _outputSuspendedLabel->setContentsMargins(5, 5, 5, 5);

//            //enable activation of "Xon/Xoff" link in label
//            _outputSuspendedLabel->setTextInteractionFlags(Qt::LinksAccessibleByMouse |
//                                                          Qt::LinksAccessibleByKeyboard);
//            _outputSuspendedLabel->setOpenExternalLinks(true);
//            _outputSuspendedLabel->setVisible(false);

//            _gridLayout->addWidget(_outputSuspendedLabel);
//            _gridLayout->addItem( new QSpacerItem(0,0,QSizePolicy::Expanding,
//                                                      QSizePolicy::Expanding),
//                                 1,0);

//    }

    _outputSuspendedLabel->setVisible(suspended);
}

uint TerminalDisplay::lineSpacing() const
{
  return _lineSpacing;
}

void TerminalDisplay::setLineSpacing(uint i)
{
    if ( i != _lineSpacing ) {
      _lineSpacing = i;
      setVTFont(font()); // Trigger an update.
      emit lineSpacingChanged();
    }
}

int TerminalDisplay::margin() const
{
    return _topBaseMargin;
}

void TerminalDisplay::setMargin(int i)
{
    _topBaseMargin = i;
    _leftBaseMargin = i;
}

/* ------------------------------------------------------------------------- */
/*                                                                           */
/*                              Sideways panning                             */
/*                                                                           */
/* ------------------------------------------------------------------------- */

void TerminalDisplay::setMinimumColumns(int columns)
{
    columns = qMax(0, columns);
    if (_minimumColumns == columns)
        return;

    _minimumColumns = columns;
    propagateSize();
    update();
    emit minimumColumnsChanged();
}

// A low-resolution profile is drawn into a texture with fewer pixels than the
// item has (textureResolutionScale in PreprocessedTerminal.qml). Panned by whole
// pixels of that texture, a glyph covers the same ones wherever it is.
int TerminalDisplay::panStep() const
{
    if (!_lowResolutionFont || !window())
        return 1;
    return qMax(1, qRound(window()->effectiveDevicePixelRatio()));
}

// Called by calcGeometry() once it knows _columns, _contentWidth and the
// _leftMargin without a pan.
void TerminalDisplay::updatePanRange(bool narrow)
{
    const int step = panStep();
    const int hidden = narrow ? _columns * _fontWidth - _contentWidth : 0;
    _panRange = (hidden + step - 1) / step * step;

    // The column at the left edge stays there when the text size changes.
    if (_panFontWidth > 0 && _panFontWidth != _fontWidth)
        _panPosition = _panPosition * _fontWidth / _panFontWidth;
    _panFontWidth = _fontWidth;

    // An item without a width for a moment finds its pan again after it.
    if (_columns > 1)
        _panPosition = qBound(qreal(0), _panPosition, qreal(_panRange));
    _panOffset = qBound(0, qRound(_panPosition / step) * step, _panRange);
    _leftMargin -= _panOffset;
}

bool TerminalDisplay::setPanPosition(qreal position)
{
    const int step = panStep();
    _panPosition = qBound(qreal(0), position, qreal(_panRange));
    const int offset = qBound(0, qRound(_panPosition / step) * step, _panRange);
    if (offset == _panOffset)
        return false;

    _leftMargin += _panOffset - offset;
    _panOffset = offset;
    updatePromptTags();
    update();
    emit panChanged();
    return true;
}

void TerminalDisplay::panByPerson(qreal pixels)
{
    stopFollowingTyping();
    setPanPosition(_panPosition + pixels);
    emit pannedByPerson();
}

// Pans as little as brings the cells from one column to another into view, the
// last of them first, with two more on either side.
bool TerminalDisplay::panToColumns(int first, int last)
{
    const int space = qBound(0, (_contentWidth / _fontWidth - 1) / 2, 2);
    const int left = qMax(0, first - space) * _fontWidth;
    const int right = qMin(_columns, last + 1 + space) * _fontWidth;

    qreal position = _panPosition;
    if (left < position) {
        // Back to the start of the lines as soon as the cells fit with it.
        position = right <= _contentWidth ? 0 : left;
    }
    if (right > position + _contentWidth)
        position = right - _contentWidth;
    return setPanPosition(position);
}

QPointF TerminalDisplay::panWithWheel(const QPointF& pixelDelta, const QPointF& angleDelta,
                                      int modifiers, int phase, qreal scale)
{
    if (_panRange <= 0)
        return angleDelta;

    const auto larger = [](const QPointF& delta) {
        return qAbs(delta.x()) > qAbs(delta.y()) ? delta.x() : delta.y();
    };
    const bool shift = modifiers & Qt::ShiftModifier;

    // A mouse wheel: four columns a notch, as its pixels are a guess of Qt's.
    // With Shift held macOS may have turned its delta sideways already.
    if (phase == Qt::NoScrollPhase) {
        if (!shift && qAbs(angleDelta.x()) <= qAbs(angleDelta.y()))
            return angleDelta;
        panByPerson(-larger(angleDelta) / 120 * 4 * _fontWidth);
        return {};
    }

    if (phase == Qt::ScrollBegin) {
        _wheelAxis = WheelAxis::Undecided;
        _wheelTravel = QPointF();
        _wheelHeldAngle = QPointF();
    }

    if (shift) {
        if (!pixelDelta.isNull())
            panByPerson(-larger(pixelDelta) * scale);
        return {};
    }

    if (_wheelAxis == WheelAxis::Vertical)
        return angleDelta;
    if (_wheelAxis == WheelAxis::Horizontal) {
        // The phase that ends the gesture moves nothing.
        if (pixelDelta.x() != 0)
            panByPerson(-pixelDelta.x() * scale);
        return {};
    }

    // The first pixels do not tell yet which way the fingers go. What leans up
    // or down is passed on at once, for scrolling to start as soon as it does
    // in an item that has nothing to pan; what leans sideways is held, as any
    // scroll event that reaches the scroll bar moves it by a line or more.
    static const qreal DECIDING_TRAVEL = 8;
    _wheelTravel += pixelDelta;
    const bool sideways = qAbs(_wheelTravel.x()) > qAbs(_wheelTravel.y());
    if (qAbs(larger(_wheelTravel)) >= DECIDING_TRAVEL) {
        _wheelAxis = sideways ? WheelAxis::Horizontal : WheelAxis::Vertical;
        if (sideways) {
            panByPerson(-_wheelTravel.x() * scale);
            return {};
        }
    } else if (sideways) {
        _wheelHeldAngle += angleDelta;
        return {};
    }
    const QPointF angle = angleDelta + _wheelHeldAngle;
    _wheelHeldAngle = QPointF();
    return angle;
}

// The line the cursor is on, counted from the first line the session had, so
// that it goes on counting as the screen scrolls.
qint64 TerminalDisplay::cursorLine() const
{
    return qint64(_screenWindow->screen()->historyAppendCounter()) + cursorPosition().y();
}

// The column the person types at, or -1 when nothing shows where that is. A
// program that hides the cursor and draws its own (Claude Code does) inverts
// the one cell it is on: the nearest such cell to the row the hidden cursor was
// left on. Longer inverted stretches are titles, bars and chosen rows.
int TerminalDisplay::typingColumn() const
{
    if (!_screenWindow || !_screenWindow->screen())
        return -1;

    const QPoint cursor = cursorPosition();
    if (_screenWindow->screen()->getMode(MODE_Cursor))
        return cursor.x();
    if (!_image)
        return -1;

    const auto inverted = [this](int x, int y) {
        return x >= 0 && x < _usedColumns && (_image[loc(x, y)].rendition & RE_REVERSE);
    };
    for (int distance = 0; distance < _usedLines; ++distance) {
        for (const int y : { cursor.y() - distance, cursor.y() + distance }) {
            if (y < 0 || y >= _usedLines)
                continue;
            for (int x = _usedColumns - 1; x >= 0; --x) {
                if (!inverted(x, y) || inverted(x - 1, y))
                    continue;
                // A wide character has a second cell, with no character in it.
                const int end = x + 1 < _usedColumns && _image[loc(x + 1, y)].character == 0
                                ? x + 2 : x + 1;
                if (!inverted(end, y))
                    return x;
            }
        }
    }
    return -1;
}

void TerminalDisplay::panToTyping()
{
    const int column = typingColumn();
    if (column < 0)
        return;
    // The end of a composition is what is being typed.
    const int width = qMax(1, string_width(_inputMethodData.preeditString));
    panToColumns(column, qMin(column + width, _columns) - 1);
}

void TerminalDisplay::followTyping(const QString& text)
{
    if (_panRange <= 0 || !_screenWindow || !_screenWindow->screen())
        return;

    stopFollowingTyping();
    _followTyping = true;
    _followClock.start();
    _followLastLine = cursorLine() + 1 + text.count(QLatin1Char('\r')) + text.length() / _columns;
    panToTyping();
}

// Called with every new image while typed text may still be coming back.
void TerminalDisplay::followTypingOutput()
{
    if (_panRange <= 0 || _followClock.hasExpired(FOLLOW_TYPING_TIME)) {
        stopFollowingTyping();
        return;
    }

    // Further down than the typed text goes is what a command prints: its
    // cursor is wherever the output was cut, and following it would shake the
    // view. Output is read from the start of its lines; where the cursor is
    // matters again when the output pauses, as it does at the next prompt. (A
    // program that draws the whole screen, or its own cursor, may put it on
    // any line.)
    if (!_alternateScreen && _screenWindow->screen()->getMode(MODE_Cursor)
        && cursorLine() > _followLastLine) {
        setPanPosition(0);
        if (!_followPauseTimer) {
            _followPauseTimer = new QTimer(this);
            _followPauseTimer->setSingleShot(true);
            _followPauseTimer->setInterval(FOLLOW_PAUSE_TIME);
            connect(_followPauseTimer, &QTimer::timeout, this, [this] {
                if (_followTyping && _panRange > 0)
                    panToTyping();
                _followTyping = false;
            });
        }
        _followPauseTimer->start();
        return;
    }
    panToTyping();
}

void TerminalDisplay::stopFollowingTyping()
{
    _followTyping = false;
    if (_followPauseTimer)
        _followPauseTimer->stop();
}

// The pointer, with a selection being dragged, is at `pos`: at a side of the
// item with more text past it, the view pans on until the pointer leaves it.
void TerminalDisplay::updateSelectionPan(const QPoint& pos)
{
    const bool left = pos.x() <= contentsRect().left() && _panOffset > 0;
    const bool right = pos.x() >= contentsRect().right() && _panOffset < _panRange;
    if (!left && !right) {
        if (_selectionPanTimer)
            _selectionPanTimer->stop();
        return;
    }

    _selectionPanPos = pos;
    if (!_selectionPanTimer) {
        _selectionPanTimer = new QTimer(this);
        _selectionPanTimer->setInterval(SELECTION_PAN_INTERVAL);
        connect(_selectionPanTimer, &QTimer::timeout, this, &TerminalDisplay::selectionPanEvent);
    }
    if (!_selectionPanTimer->isActive())
        _selectionPanTimer->start();
}

void TerminalDisplay::selectionPanEvent()
{
    if (_actSel == 0 || _panRange <= 0) {
        _selectionPanTimer->stop();
        return;
    }

    // Faster the further out the pointer is.
    const QPoint pos = _selectionPanPos;
    const bool left = pos.x() <= contentsRect().left();
    const int distance = left ? contentsRect().left() - pos.x() : pos.x() - contentsRect().right();
    const int cells = qMin(1 + distance / (2 * _fontWidth), 6);
    panByPerson((left ? -cells : cells) * _fontWidth);

    // On the same line: above or below the text, each call would scroll.
    const int top = _topMargin;
    const int bottom = qMax(top, _topMargin + _usedLines * _fontHeight - 1);
    extendSelection(QPoint(pos.x(), qBound(top, pos.y(), bottom)));
}

AutoScrollHandler::AutoScrollHandler(QWidget* parent)
: QObject(parent)
, _timerId(0)
{
    parent->installEventFilter(this);
}
void AutoScrollHandler::timerEvent(QTimerEvent* event)
{
    if (event->timerId() != _timerId)
        return;

    QMouseEvent mouseEvent(QEvent::MouseMove,
                           widget()->mapFromGlobal(QCursor::pos()),
                           QCursor::pos(),
                           Qt::NoButton,
                           Qt::LeftButton,
                           Qt::NoModifier);

    QApplication::sendEvent(widget(),&mouseEvent);
}
bool AutoScrollHandler::eventFilter(QObject* watched,QEvent* event)
{
    Q_ASSERT( watched == parent() );
    Q_UNUSED( watched )

    QMouseEvent* mouseEvent = (QMouseEvent*)event;
    switch (event->type())
    {
        case QEvent::MouseMove:
        {
            bool mouseInWidget = widget()->rect().contains(mouseEvent->pos());

            if (mouseInWidget)
            {
                if (_timerId)
                    killTimer(_timerId);
                _timerId = 0;
            }
            else
            {
                if (!_timerId && (mouseEvent->buttons() & Qt::LeftButton))
                    _timerId = startTimer(100);
            }
                break;
        }
        case QEvent::MouseButtonRelease:
            if (_timerId && (mouseEvent->buttons() & ~Qt::LeftButton))
            {
                killTimer(_timerId);
                _timerId = 0;
            }
        break;
        default:
        break;
    };

    return false;
}

// QMLTermWidget specific functions ///////////////////////////////////////////

void TerminalDisplay::emitCurrentSizeIfActive()
{
    if (_onlooker || (!_sessionSizeActive && !_backgroundSizeActive))
        return;

    _lastEmittedHeight = _contentHeight;
    _lastEmittedWidth = _contentWidth;
    emit changedContentSizeSignal(_contentHeight, _contentWidth);
}

void TerminalDisplay::scheduleVisibleRepaint()
{
    if (_visibleRepaintPending)
        return;

    _visibleRepaintPending = true;

    // Restored background tabs can finish replay while hidden. Repaint from
    // the current screen image once the item is actually visible, so the user
    // does not need to type or scroll to populate the surface.
    QTimer::singleShot(0, this, [this]() {
        _visibleRepaintPending = false;

        if (!_sessionSizeActive || !isVisible() || !_screenWindow)
            return;

        if (columns() < 2 || lines() < 2)
            return;

        updateImage();
    });
}

void TerminalDisplay::setSessionSizeActive(bool active)
{
    if (_sessionSizeActive == active)
        return;

    _sessionSizeActive = active;
    emit sessionSizeActiveChanged();

    if (_sessionSizeActive && isVisible() && _screenWindow) {
        emitCurrentSizeIfActive();
        scheduleVisibleRepaint();
    }
}

void TerminalDisplay::setOnlooker(bool onlooker)
{
    if (_onlooker == onlooker)
        return;
    _onlooker = onlooker;
    emit onlookerChanged();
}

QSize TerminalDisplay::sessionSize() const
{
    const Screen *screen = _screenWindow ? _screenWindow->screen() : nullptr;
    return screen ? QSize(screen->getColumns(), screen->getLines()) : QSize();
}

void TerminalDisplay::setBackgroundSizeActive(bool active)
{
    if (_backgroundSizeActive == active)
        return;

    _backgroundSizeActive = active;
    emit backgroundSizeActiveChanged();

    // Hidden, so nothing to repaint: only the session's size follows.
    if (_backgroundSizeActive && _screenWindow)
        emitCurrentSizeIfActive();
}

void TerminalDisplay::geometryChange(const QRectF &newGeometry, const QRectF &oldGeometry)
{
    if (newGeometry != oldGeometry) {
        resizeEvent(NULL);
        // Force FBO reallocation at the new size to prevent Qt from
        // stretching the old texture to fit the new geometry during resize.
        // Not as it only moves: the size QML gives a low resolution font's
        // texture is bound to this item's, and would not be set again.
        QSize newTexSize(qMax(1, (int)newGeometry.width()),
                         qMax(1, (int)newGeometry.height()));
        if (newGeometry.size() != oldGeometry.size() && textureSize() != newTexSize)
            setTextureSize(newTexSize);
        if (_sessionSizeActive && isVisible() && _screenWindow)
            scheduleVisibleRepaint();
        update();   // Always mark FBO dirty on geometry change
    }

    QQuickPaintedItem::geometryChange(newGeometry,oldGeometry);
}

void TerminalDisplay::update(const QRegion &region)
{
    Q_UNUSED(region);
    // TODO this function might be optimized
//        foreach (QRect rect, region.rects()) {
//            QQuickPaintedItem::update(rect.adjusted(-1, -1, +1, +1));
//        }
    QQuickPaintedItem::update(region.boundingRect().adjusted(-1, -1, +1, +1));
}

void TerminalDisplay::update()
{
    QQuickPaintedItem::update(contentsRect());
}

QRect TerminalDisplay::contentsRect() const
{
    return QRect(0, 0, this->width(), this->height());
}

/* ------------------------------------------------------------------------- */
/*                                                                           */
/*               GPU text-rendering (Phase 1 scaffold + Phase 2a text)       */
/*                                                                           */
/* ------------------------------------------------------------------------- */

// Process-wide opt-in for the GPU scene-graph renderer, read ONCE (the first
// time any TerminalDisplay is constructed) and cached for the life of the
// process. It is a DETERMINISTIC marker-file check — true iff the file
//   ~/.crt-plus-gputext
// exists. Toggle with:
//   touch ~/.crt-plus-gputext    (enable)
//   rm    ~/.crt-plus-gputext    (disable / default)
// then relaunch CRT Plus.
//
// Why a file, not QSettings: the .app's QSettings domain proved ambiguous — a
// Finder-launched bundle failed to read the key that `defaults write
// jp.bitsbytes.crt-plus …` set, and only worked once the key was written to
// every candidate domain. A home-dir file is unambiguous for every launch
// context (Finder, Dock, CLI) and trivially inspectable. An env var was already
// rejected because it does NOT propagate to a Finder-launched .app.
//
// This is the MASTER gate only. It is read once and cached, but the per-pane
// renderer is NOT static: when this returns true, updatePaintNode() decides GPU vs
// legacy PER INSTANCE via _useGpuTextNow() (master AND !_lowResolutionFont), and a
// pane may switch node families at runtime when its profile's low-res flag flips.
// The base class's unchecked static_cast<QSGPainterNode*>(oldNode) is made safe by
// the explicit node-family swap in updatePaintNode() (it never hands the base a GPU
// node nor the GPU builder a QSGPainterNode), NOT by this being process-static.
bool TerminalDisplay::gpuTextEnabled()
{
    static const bool enabled = QFileInfo::exists(
        QDir::homePath() + QStringLiteral("/.crt-plus-gputext"));
    return enabled;
}

QSGNode *TerminalDisplay::updatePaintNode(QSGNode *oldNode, UpdatePaintNodeData *data)
{
    // PER-INSTANCE renderer decision for THIS frame: GPU iff the master flag is on
    // AND this pane is not low-res (retro). _lowResolutionFont is bound from QML to
    // the profile's FontManager.lowResolutionFont, so this value can FLIP at runtime
    // on a live profile switch — the renderer follows the profile. (Render-thread
    // read of a GUI-thread-written bool; the write side calls update() which forces
    // this re-evaluation, and the sync window blocks the GUI thread so we never see
    // a torn value.)
    const bool wantGpu = _useGpuTextNow();

    // ---- Node-family swap (legacy <-> GPU) ----
    //
    // _gpuModeActive is the family that built the node the SG currently holds (==
    // oldNode's family when oldNode != nullptr). If the desired family differs, we
    // must tear down the old family's node and build the new one WITHOUT ever
    // handing the base our GPU node or our GPU builder a QSGPainterNode (the base's
    // updatePaintNode() static_casts oldNode to QSGPainterNode* unchecked).
    //
    // NOTE on a null oldNode: the SG can drop the stored node (window change / SG
    // invalidation) and call us with oldNode == nullptr even when no family change
    // occurred. Both families rebuild-from-scratch on a null node anyway (the GPU
    // branch recreates _gpuRootNode; the base creates a fresh QSGPainterNode), so a
    // null oldNode is always safe regardless of _gpuModeActive. We only need the
    // teardown below when oldNode is non-null AND the family is actually changing.
    if (wantGpu != _gpuModeActive) {
        if (wantGpu) {
            // legacy -> GPU. oldNode (if any) is the base's QSGPainterNode. Delete
            // it so the SG drops it, and build our GPU tree from a NULL root below.
            // We NEVER pass this QSGPainterNode into buildGpuNodes().
            //
            // TODO(UAF): deleting the base's painter node leaves QQuickPaintedItem's
            // private d->node DANGLING (we cannot null it — it is private). Verified
            // SAFE for the current Qt (6.10.1): the base reads d->node only via the
            // oldNode parameter we control (we never re-enter the base's
            // updatePaintNode on the GPU path) and overwrites d->node before reading
            // when it next builds; releaseResources() merely nulls it; our
            // geometryChange() override calls update()/setTextureSize() but not the
            // base's node teardown. So no live deref of the stale d->node exists
            // today. The HAZARD if Qt changes: a base path that dereferences d->node
            // WITHOUT first going through our oldNode (e.g. a future
            // releaseResources()/invalidateSceneGraph() variant, or a base
            // geometryChange that touches d->node) would deref freed memory. Re-audit
            // qquickpainteditem.cpp on every Qt bump; the clean fix is a tiny
            // QQuickPaintedItem subclass exposing a "forget node" hook, or routing
            // the GPU tree through a child item instead of swapping families on one.
            delete oldNode;
            oldNode = nullptr;
            _gpuBackgroundNode = nullptr;
            _gpuClipNode = nullptr;
            _gpuLineNodes.clear();        // pointers only; subtree already freed
            _gpuRootNode = nullptr;
        } else {
            // GPU -> legacy. oldNode (if any) is our GPU root. Delete it: being the
            // root of an OwnedByParent subtree, this frees every container + pooled
            // bg/text node with it. Drop our typed caches so they can't dangle, then
            // delegate to the base with a NULL oldNode so it builds a FRESH
            // QSGPainterNode (the base never sees our node). The pooled-node pointers
            // in _gpuLineNodes were children of the freed root — clear() drops the
            // now-dangling pointers WITHOUT deleting (the root delete already freed
            // them). The font-keyed layout cache is not a node cache and stays valid.
            delete oldNode;
            oldNode = nullptr;
            _gpuRootNode = nullptr;
            _gpuBackgroundNode = nullptr;
            _gpuClipNode = nullptr;
            _gpuLineNodes.clear();
            _gpuModeActive = false;
            // The base path emits imagePainted() from paint() (unchanged), so the
            // PreprocessedTerminal activity/burn-in cadence resumes naturally.
            return QQuickPaintedItem::updatePaintNode(nullptr, data);
        }
        _gpuModeActive = true;
    }

    // Legacy (default) path: hand control entirely back to QQuickPaintedItem so
    // the QImage->texture software renderer is byte-for-byte unchanged. The
    // imagePainted() cadence for this path is still driven from paint()
    // (emit at the end of paint()), exactly as before. Reached when the master
    // flag is OFF, or it is ON but THIS pane is low-res (retro) — and, after the
    // swap block above, oldNode is guaranteed to be the base's QSGPainterNode
    // family (or nullptr), never our GPU node.
    if (!wantGpu) {
        _gpuModeActive = false; // keep the tracker honest on the steady-state legacy path
        return QQuickPaintedItem::updatePaintNode(oldNode, data);
    }

    // ---- GPU scene-graph path (opt-in, crisp profiles only) ----
    //
    // THREADING: this runs on the scene-graph render thread with the GUI thread
    // blocked. We touch ONLY QSG* nodes and plain reads of our own members here
    // — never QML, timers, or signals directly. imagePainted() is dispatched as
    // a queued GUI-thread emission (below), never emitted inline.
    //
    // For an instance that ran this path last frame, oldNode is our own
    // _gpuRootNode. We never call the base here, so the framework never
    // static_casts our node to QSGPainterNode. (_gpuModeActive == true here.)

    // The root node returned from updatePaintNode() is owned by the scene graph:
    // it is handed back as oldNode each frame and deleted by the SG when the item
    // is destroyed (which also deletes its children, default OwnedByParent=true).
    // _gpuRootNode is a non-owning cache for clarity/diagnostics only. Whenever we
    // (re)create the root we MUST drop the cached child handles too, so they can
    // never dangle onto a freed subtree from a previous root.
    QSGNode *root = oldNode;
    if (!root) {
        root = new QSGNode();
        // A null oldNode means the SG had no prior node for this item (first frame,
        // or the SG destroyed the old root — which, OwnedByParent, already deleted
        // every container + pooled bg/text node). So the raw pointers cached in
        // _gpuBackgroundNode / _gpuLineNodes are stale; drop them BEFORE building so
        // buildGpuNodes() recreates the subtree from scratch under the new root.
        // (.clear() only drops the now-dangling pointers — it must NOT delete them;
        // the SG already freed that subtree.) The font-keyed layout cache is NOT a
        // node cache and stays valid across a root rebuild, so it is intentionally
        // left intact here (re-shaping would be wasted work).
        _gpuBackgroundNode = nullptr;
        _gpuClipNode = nullptr;
        _gpuLineNodes.clear();
    }
    _gpuRootNode = root;

    // Build the frame's content (window background + per-cell/run backgrounds +
    // per-line glyph runs) under root. All node mutation happens here on the
    // render thread. The window-bg node and per-line containers are recovered via
    // explicit typed handles (_gpuBackgroundNode / _gpuLineNodes), never via
    // firstChild()/childAtIndex() positional identity — an unchecked downcast onto
    // a foreign node type would be UB.
    buildGpuNodes(root);

    // Coalesced imagePainted(): AT MOST one queued GUI-thread emission per
    // rendered frame, NOT a 1:1 signal-per-frame count. The _gpuImagePaintedQueued
    // flag coalesces: if several render frames complete before the GUI thread
    // drains the queued lambda, they collapse into a single emission. That is fine
    // because PreprocessedTerminal's _activityTimer / burn-in / renderGate only
    // need an EDGE ("terminal content changed since the last GUI tick"), not a
    // per-frame count or pixel data. Never touch the timers/signal from this
    // (render) thread directly.
    if (!_gpuImagePaintedQueued) {
        _gpuImagePaintedQueued = true;
        QMetaObject::invokeMethod(this, [this]() {
            _gpuImagePaintedQueued = false;
            emit imagePainted();
        }, Qt::QueuedConnection);
    }

    return root;
}

// Drop the whole shaped-layout cache. Called from buildGpuNodes() on the render
// thread when the display font changed (key mismatch), so a font/zoom/spacing
// swap re-shapes everything (which it must anyway). Render-thread-only — never
// touched from fontChange() on the GUI thread, to keep ALL cache access on one
// thread (no lock needed).
void TerminalDisplay::clearGpuLayoutCache()
{
    _gpuLayoutCache.clear();
    _gpuLayoutLru.clear();
}

// Return a shaped QTextLayout for (text, font, rendition, fg), shaping+inserting
// on a miss and reusing it on a hit. A SCROLL moves identical run content to a
// new position WITHOUT changing the shaped run, so the cache turns each such run
// from a CoreText/HarfBuzz shaping pass into an O(1) lookup — re-positioning is
// done by the caller (cheap origin math). Bounded LRU. Returns a borrowed
// pointer owned by the cache; valid until the next eviction. Render-thread-only.
QTextLayout* TerminalDisplay::getGpuLayout(const std::wstring& text, const QFont& font,
                                           quint16 rendition, const QString& fontKey,
                                           qreal& outAscent)
{
    // Font change invalidates every cached shaping. Detect it here (render
    // thread) by comparing the font key string, not in fontChange() (GUI thread).
    if (_gpuLayoutCacheFontKey != fontKey) {
        clearGpuLayoutCache();
        _gpuLayoutCacheFontKey = fontKey;
    }

    GpuLayoutKey key{ text, rendition };

    auto it = _gpuLayoutCache.find(key);
    if (it != _gpuLayoutCache.end()) {
        // Hit: promote to MRU (front) and return the cached layout.
        _gpuLayoutLru.splice(_gpuLayoutLru.begin(), _gpuLayoutLru, it->second.lruIt);
        outAscent = it->second.ascent;
        return it->second.layout.get();
    }

    // Miss: shape once and insert.
    auto layout = std::make_unique<QTextLayout>(QString::fromStdWString(text), font);
    QTextOption opt;
    opt.setTextDirection(Qt::LeftToRight);   // LTR override (legacy LTR_OVERRIDE_CHAR)
    opt.setWrapMode(QTextOption::NoWrap);     // single-line fragment, never wrap
    layout->setTextOption(opt);

    layout->beginLayout();
    QTextLine tl = layout->createLine();
    qreal ascent = 0, width = 0;
    if (tl.isValid()) {
        // Generous width so NoWrap never clips; the run is monospace and short.
        tl.setLineWidth(qreal(qMax(1, (int)text.size()) * qMax(1, _fontWidth)) * 4 + 4);
        tl.setPosition(QPointF(0, 0));
        ascent = tl.ascent();
        width  = tl.naturalTextWidth();
    } else {
        ascent = QFontMetricsF(font).ascent();
    }
    layout->endLayout();

    // Evict LRU tail until within bound (account for the entry we are about to add).
    while ((int)_gpuLayoutCache.size() >= GPU_LAYOUT_CACHE_MAX && !_gpuLayoutLru.empty()) {
        const GpuLayoutKey& victim = _gpuLayoutLru.back();
        _gpuLayoutCache.erase(victim);
        _gpuLayoutLru.pop_back();
    }

    _gpuLayoutLru.push_front(key);
    GpuLayoutEntry entry;
    entry.layout = std::move(layout);
    entry.ascent = ascent;
    entry.width  = width;
    entry.lruIt  = _gpuLayoutLru.begin();
    auto res = _gpuLayoutCache.emplace(key, std::move(entry));
    outAscent = ascent;
    return res.first->second.layout.get();
}

// GPU content builder (Phase 2a render model + Phase 2b reuse/cache).
// Render-thread only (called from updatePaintNode()). Rebuilds the window
// background, per-run backgrounds and per-line glyph runs from the current
// _image. Geometry is in LOGICAL pixels (same as the legacy path); the scene
// graph rasterizes glyphs at the render context's device pixel ratio (see
// QSGTextMaskMaterial::updateCache), giving parity with the legacy QImage path's
// device-resolution backing store — so crisp profiles stay crisp at 5K without
// us scaling geometry by DPR (doing so would double-apply and mis-size the text).
//
// Node tree (children OwnedByParent):
//   root
//   ├── _gpuBackgroundNode               (window bg fill, painted first/behind)
//   └── _gpuLineNodes[line].container    (one container per visible line;
//                                         in _gpuClipNode when panned)
//        ├── QSGRectangleNode … …        (reused per-run solid bg, != window bg)
//        └── QSGTextNode … …             (reused per-run glyph run, setColor(fg))
//
// GHOSTING + LEAK FIX (see GpuLine in the header): the old builder cleared each
// container with removeAllChildNodes() (which DETACHES but does NOT delete —
// verified in qtdeclarative v6.10.1 qsgnode.cpp) and created fresh nodes every
// frame. That leaked every per-run node per frame and left correctness to the
// renderer's detach-drops-from-batch behavior. We now own POOLS of bg/text nodes
// per line and reuse them in place: each frame updates exactly the slots used,
// then detaches+caches the unused tail (so they are reused next frame, never
// leaked, never left in the live tree). The live container therefore holds
// EXACTLY this frame's nodes — a hard, explicit "no residue" invariant.
void TerminalDisplay::buildGpuNodes(QSGNode *root)
{
    QQuickWindow *win = window();
    if (!win)
        return; // createRectangleNode/createTextNode return null before SG init

    const QSizeF itemSize = size();

    // --- Window background (legacy: paint() drawBackground(window bg, useOpacity)) ---
    // Full-item fill with the profile/scheme background color, OPAQUE for opaque
    // profiles. This fill is the per-frame eraser: it is appended first (painted
    // behind) and covers the whole item rect every frame, so any cell that had a
    // glyph last frame and is blank this frame is overpainted — no stale text can
    // survive within the item. Legacy applies _opacity with CompositionMode_Source
    // when there is no background image; we fold _opacity into the rect alpha so
    // transparent-terminal profiles match. (Background IMAGE modes are a Phase-3
    // overlay; a crisp profile with a bg image falls back to the legacy renderer.)
    if (!_gpuBackgroundNode) {
        if (QSGRectangleNode *bg = win->createRectangleNode()) {
            root->appendChildNode(bg);
            _gpuBackgroundNode = bg;
        }
    }
    if (_gpuBackgroundNode) {
        QColor winBg = palette().window().color();
        if (_backgroundImage.isNull())
            winBg.setAlphaF(_opacity);
        _gpuBackgroundNode->setColor(winBg);
        _gpuBackgroundNode->setRect(QRectF(QPointF(0, 0), itemSize));
    }

    if (!_image)
        return;

    const QColor windowBgColor = palette().window().color();
    // Font key for the layout cache: identifies the shaping font generation.
    // m_font is invariant for the whole frame; toString() captures family + size
    // + style so a profile/zoom/spacing swap (new m_font) misses → cache resets.
    // Append the grid metrics that ALSO affect shaping but are NOT in toString():
    // the GPU letter-spacing (forces the monospace advance) and _fontWidth it is
    // derived from. Belt-and-suspenders — these only change when m_font does, but
    // keying on them guarantees a cached layout is never reused at a different grid.
    const QString fontKey = font().toString()
                          + QStringLiteral("|fw=%1|ls=%2")
                                .arg(_fontWidth)
                                .arg(_gpuLetterSpacing, 0, 'f', 3);

    const int usedLines = qMax(0, _usedLines);

    // --- Cmd-hover hotspot underline (parity with the legacy paintFilters) ---
    // The legacy QPainter path underlines the hovered URL/path in paintFilters(),
    // which the GPU path never calls, so crisp (GPU) profiles showed no hover
    // underline (in a shell OR a mouse-reporting TUI alike). Mirror the exact
    // legacy predicate here and draw a thin quad per hovered line in the per-line
    // loop below. underlinePos() is the baseline-relative offset (computed once).
    const bool drawHoverUnderline = _modifierHighlight && !_mouseOverHotspotArea.isEmpty();
    const int hoverUnderlineOffset = drawHoverUnderline ? QFontMetrics(font()).underlinePos() : 0;

    // --- Drop containers beyond the used-line count (e.g. grid shrank) ---
    // removeChildNode() + delete frees the container and, being OwnedByParent, its
    // pooled quads + text nodes with it. (These were live in the tree, so delete
    // is correct here — distinct from the per-frame tail-detach below, which
    // KEEPS unused pool nodes for reuse.)
    QSGNode *linesParent = updateGpuClip(root);
    for (int line = usedLines; line < (int)_gpuLineNodes.size(); ++line) {
        if (QSGNode *c = _gpuLineNodes[line].container) {
            linesParent->removeChildNode(c);
            delete c; // deletes pooled children (OwnedByParent); pools go with it
        }
    }
    if ((int)_gpuLineNodes.size() != usedLines)
        _gpuLineNodes.resize(usedLines);

    for (int line = 0; line < usedLines; ++line) {
        GpuLine& gl = _gpuLineNodes[line];

        // Per-line container, created once and kept appended in grid order so the
        // tree stays ordered behind→front (bg fill, then line 0..n).
        if (!gl.container) {
            gl.container = new QSGNode();
            gl.container->setFlag(QSGNode::OwnedByParent, true);
            linesParent->appendChildNode(gl.container);
        }
        QSGNode* container = gl.container;

        // DETACH-ALL then APPEND-USED (the no-residue, no-double-append model):
        // removeAllChildNodes() unlinks every previously-attached pooled node
        // (markDirty(DirtyNodeRemoved) so the renderer drops them; it does NOT
        // delete them — we keep ownership via gl.bgPool/gl.textPool). After this
        // the container is empty, so every appendChildNode() below is on an
        // UNPARENTED node (appendChildNode asserts no existing parent — appending
        // a still-attached node would corrupt the sibling list). We then append
        // exactly this frame's used nodes in emit order. Net: the container holds
        // ONLY this frame's content (no ghost), nodes/geometry are reused (no
        // per-frame alloc), and nothing leaks. Relinking sibling pointers is
        // trivial next to glyph shaping (which the layout cache elides).
        container->removeAllChildNodes();

        // Cursors index the next reusable slot in each pool; we append every
        // used node (container is empty after the detach above).
        int bgCursor = 0;
        int textCursor = 0;

        // Rect covering exactly this one grid line, in widget coordinates, so the
        // shared cell-walk clamps to [this line] only. Mirrors the inverse of
        // drawContents()'s luy/rly clamp (rect.top()/bottom() → line index).
        const int yTop = _topMargin + _fontHeight * line;
        // The whole line also when only part of it is in view (see paint()):
        // its runs, and so their shaped layouts, stay the same at every pan.
        const QRect lineRect(_leftMargin, yTop,
                             _panRange > 0 ? _columns * _fontWidth
                                           : qMax(1, (int)itemSize.width()),
                             _fontHeight);

        walkVisibleRuns(lineRect, [&](const TextRun& run)
        {
            // walkVisibleRuns may advance its own y for double-height lines; guard
            // so a run only contributes to its own line's container.
            if (run.line != line)
                return;

            const QRect area = runTextArea(run);
            const Character* style = run.style;

            // --- Per-run background (legacy: drawTextFragment draws bg only when
            //     it differs from the window bg, fully opaque) ---
            const QColor runBg = style->backgroundColor.color(_colorTable);
            if (runBg != windowBgColor) {
                // Reuse a pooled bg quad if available, else create one.
                QSGRectangleNode* bgq = nullptr;
                if (bgCursor < (int)gl.bgPool.size()) {
                    bgq = gl.bgPool[bgCursor];
                } else if ((bgq = win->createRectangleNode())) {
                    gl.bgPool.push_back(bgq);
                }
                if (bgq) {
                    bgq->setColor(runBg);
                    bgq->setRect(QRectF(area));
                    // Container was emptied at the top of the line, so this pooled
                    // node is unparented → safe to append. Runs are emitted
                    // left→right and do not overlap in x, so a later run's bg quad
                    // never paints over an earlier run's text even though bg/text
                    // interleave in append order.
                    container->appendChildNode(bgq);
                    bgCursor++;
                }
            }

            // --- Cursor (port of drawCursor() / the RE_CURSOR branch of
            //     drawTextFragment()) ---
            // The RE_CURSOR cell always breaks into its own 1-cell run (its
            // rendition byte differs), so `area` here is exactly the cursor cell
            // and `style` is the cursor cell. We draw the cursor as scene-graph
            // geometry from the SHARED bg pool (it is a QSGRectangleNode, same type
            // as run backgrounds) and append it NOW, BEFORE the run's text node, so
            // a filled block paints BEHIND its (inverted) glyph — and so it is drawn
            // even when the cursor sits on a blank cell (the text path early-returns
            // on run.text.empty() below). Legacy gates on !_cursorBlinking (cursor is
            // visible in the blink-OFF phase); match that. (The legacy outline
            // drawRect is omitted: QMLTermWidget always fills the whole cursorRect
            // over it — `if(true)` at drawCursor() — so the filled block is the only
            // visible result.)
            bool invertCursorGlyph = false;
            if ((style->rendition & RE_CURSOR) && !_cursorBlinking) {
                // Same vertical metric as drawCursor(): full height when
                // m_full_cursor_height, else trimmed by (_lineSpacing - 1).
                QRect cursorRect = area;
                cursorRect.setHeight(_fontHeight -
                                     ((m_full_cursor_height) ? 0 : _lineSpacing - 1));

                // Legacy cursor pen/fill color: explicit _cursorColor, else the
                // cell foreground (same precedence as drawCursor()).
                const QColor cursorColor =
                    _cursorColor.isValid() ? _cursorColor
                                           : style->foregroundColor.color(_colorTable);

                // Shape geometry mirrors drawCursor(): block fills cursorRect;
                // underline is a 1px bar at the bottom edge; i-beam a 1px bar at the
                // left edge (drawLine with the default 1px pen → 1px rects here).
                QRectF cursorGeom;
                bool drawCursorQuad = true;
                bool drawCustomCursorGlyph = false;
                if (_cursorShape == Emulation::KeyboardCursorShape::BlockCursor) {
                    cursorGeom = QRectF(cursorRect);
                    // Match drawCursor(): a custom _cursorCharacter is drawn centered
                    // in the block (below); otherwise, with no explicit cursor color,
                    // invert the cell text so the character stays readable on the
                    // filled block (glyph drawn in the cell bg color).
                    if (!_cursorCharacter.isEmpty())
                        drawCustomCursorGlyph = true;
                    else if (!_cursorColor.isValid())
                        invertCursorGlyph = true;
                } else if (_cursorShape == Emulation::KeyboardCursorShape::UnderlineCursor) {
                    cursorGeom = QRectF(cursorRect.left(), cursorRect.bottom(),
                                        cursorRect.width(), 1);
                } else if (_cursorShape == Emulation::KeyboardCursorShape::IBeamCursor) {
                    cursorGeom = QRectF(cursorRect.left(), cursorRect.top(),
                                        1, cursorRect.height());
                } else {
                    drawCursorQuad = false;
                }

                if (drawCursorQuad) {
                    QSGRectangleNode* cq = nullptr;
                    if (bgCursor < (int)gl.bgPool.size()) {
                        cq = gl.bgPool[bgCursor];
                    } else if ((cq = win->createRectangleNode())) {
                        gl.bgPool.push_back(cq);
                    }
                    if (cq) {
                        cq->setColor(cursorColor);
                        cq->setRect(cursorGeom);
                        container->appendChildNode(cq);
                        bgCursor++;
                    }
                }

                // Custom cursor glyph (port of drawCursor()'s _cursorCharacter
                // branch): the first character at 65% of the terminal font pixel
                // size plus 5px (floor 6px), centered on its tight bounding rect,
                // in the cell background color, over the filled block. The cell's
                // own text is not drawn, so the block shows only this glyph.
                if (drawCustomCursorGlyph) {
                    QFont charFont = font();
                    const int charSize = qMax(6, charFont.pixelSize() * 65 / 100) + 5;
                    charFont.setPixelSize(charSize);
                    const QString ch = _cursorCharacter.left(1);
                    const QFontMetrics fm(charFont);
                    const QRect tight = fm.tightBoundingRect(ch);
                    const int glyphX = cursorRect.center().x() - tight.width() / 2 - tight.x();
                    const int glyphBaseline = cursorRect.center().y() - tight.height() / 2 - tight.y();

                    // One-character layout, not the shared run cache: that cache is
                    // keyed on the terminal font, and this glyph uses its own size.
                    QTextLayout glyphLayout(ch, charFont);
                    QTextOption glyphOpt;
                    glyphOpt.setWrapMode(QTextOption::NoWrap);
                    glyphLayout.setTextOption(glyphOpt);
                    glyphLayout.beginLayout();
                    QTextLine glyphLine = glyphLayout.createLine();
                    qreal glyphAscent = fm.ascent();
                    if (glyphLine.isValid()) {
                        glyphLine.setLineWidth(qreal(charSize) * 4 + 4);
                        glyphLine.setPosition(QPointF(0, 0));
                        glyphAscent = glyphLine.ascent();
                    }
                    glyphLayout.endLayout();

                    QSGTextNode* glyphNode = nullptr;
                    if (textCursor < (int)gl.textPool.size()) {
                        glyphNode = gl.textPool[textCursor];
                    } else if ((glyphNode = win->createTextNode())) {
                        gl.textPool.push_back(glyphNode);
                    }
                    if (glyphNode) {
                        glyphNode->setRenderType(QSGTextNode::QtRendering);
                        glyphNode->clear();
                        glyphNode->setColor(style->backgroundColor.color(_colorTable));
                        // origin.y + line ascent == baseline (see the run text below).
                        glyphNode->addTextLayout(QPointF(glyphX, glyphBaseline - glyphAscent),
                                                 &glyphLayout);
                        container->appendChildNode(glyphNode);
                        textCursor++;
                    }
                    return;
                }
            }

            // --- Text ---
            // Skip blinking-hidden and concealed runs exactly as drawCharacters()
            // does; box/line-draw still rendered as font glyphs (2b geometry hook).
            if (_blinking && (style->rendition & RE_BLINK))
                return;
            if (style->rendition & RE_CONCEAL)
                return;
            if (run.text.empty())
                return;

            // Run font: display font + run rendition, exactly as drawCharacters()
            // (intense→bold gated by _boldIntense, italic by _italicEnabled;
            // underline/strikeout/overline honor rendition or a font-level flag).
            QFont runFont = font();
            const bool useBold      = ((style->rendition & RE_BOLD) && _boldIntense) || runFont.bold();
            const bool useUnderline = (style->rendition & RE_UNDERLINE) || runFont.underline();
            const bool useItalic    = ((style->rendition & RE_ITALIC) && _italicEnabled) || runFont.italic();
            const bool useStrikeOut = (style->rendition & RE_STRIKEOUT) || runFont.strikeOut();
            const bool useOverline  = (style->rendition & RE_OVERLINE) || runFont.overline();
            runFont.setBold(useBold);
            runFont.setItalic(useItalic);
            runFont.setUnderline(useUnderline);
            runFont.setStrikeOut(useStrikeOut);
            runFont.setOverline(useOverline);
            // Force the monospace grid: each glyph advances exactly _fontWidth.
            // QTextLayout otherwise uses the font's natural fractional advance, so a
            // long run would drift left ~0.6px/cell (~5 cells across an 80-col line),
            // detaching the text from the cell grid and the (grid-positioned) cursor.
            // AbsoluteSpacing is ADDITIVE (natural + spacing), and _gpuLetterSpacing
            // == _fontWidth - naturalAdvance, so the sum is _fontWidth per cell.
            // Kerning is already off (setVTFont), so spacing is uniform. Spacing must
            // be set BEFORE shaping (getGpuLayout builds the QTextLayout from this
            // font) and is part of the cache key via _fontWidth in fontKey below.
            if (_gpuLetterSpacing > 0.0)
                runFont.setLetterSpacing(QFont::AbsoluteSpacing, _gpuLetterSpacing);

            // Under a filled block cursor (no explicit cursor color, no custom
            // cursor glyph) the cell text is inverted so it reads over the block:
            // drawCharacters() uses style->backgroundColor when invertCharacterColor
            // is set — mirror that here by drawing the glyph in the cell bg color.
            const QColor fg = invertCursorGlyph
                ? style->backgroundColor.color(_colorTable)
                : style->foregroundColor.color(_colorTable);

            // Shaped layout from the LRU cache (scroll reuses identical runs).
            // Key on the FULL rendition byte so bold/italic/underline/etc. variants
            // never collide. The run font's style flags are derived from rendition,
            // so (text, rendition) fully determines the shaped result for this font
            // generation — keying on rendition is equivalent to keying on runFont.
            // fg is NOT in the key: color is applied on the node (setColor), not the
            // layout, so one shaped layout serves all colors of the same glyphs.
            qreal lineAscent = 0;
            QTextLayout* layout = getGpuLayout(run.text, runFont, style->rendition,
                                               fontKey, lineAscent);

            // Reuse a pooled text node if available, else create one.
            QSGTextNode* textNode = nullptr;
            if (textCursor < (int)gl.textPool.size()) {
                textNode = gl.textPool[textCursor];
            } else if ((textNode = win->createTextNode())) {
                gl.textPool.push_back(textNode);
            }
            if (!textNode)
                return;

            // QtRendering = distance-field GPU glyphs (the project's whole point).
            textNode->setRenderType(QSGTextNode::QtRendering);
            // A reused text node must be emptied before re-adding glyphs, else the
            // PREVIOUS frame's run stays in its geometry (THIS is exactly the
            // ghosting failure mode for in-place node reuse). clear() drops all
            // prior glyph runs so addTextLayout() below sets the node's content to
            // ONLY this frame's run.
            textNode->clear();
            textNode->setColor(fg);

            // Position: legacy draws with Qt::AlignBottom so the glyph baseline is
            // at area.top() + ascent. QSGTextNode offsets each run by the layout
            // line ascent internally, so origin.y + lineAscent == baseline. Match
            // the legacy ascent placement (area.y() + _fontAscent + _lineSpacing).
            const qreal baselineY = area.y() + _fontAscent + _lineSpacing;
            const QPointF origin(area.x(), baselineY - lineAscent);

            textNode->addTextLayout(origin, layout);
            container->appendChildNode(textNode);
            textCursor++;
        });

        // --- Cmd-hover hotspot underline for this line ---
        // Appended LAST so it paints over the glyph run (as legacy paintFilters
        // runs after drawContents). Reuses the per-line bg pool exactly like the
        // cursor quad above — no new node cache, torn down with the container on a
        // node-family swap. Geometry mirrors the legacy per-line rect (1px inset
        // each side); Y uses THIS path's text baseline so the bar tracks the
        // GPU-rendered glyphs. Color is the hovered cell's foreground, matching
        // the underlined text (legacy uses the char-under-cursor pen color).
        if (drawHoverUnderline && line >= _hoverStartLine && line <= _hoverEndLine) {
            const auto runs = hoverRunsOnLine(line);
            for (const auto &[hlStart, hlEnd] : runs) {
                const qreal uw = (hlEnd - hlStart) * _fontWidth - 2; // -1px each side
                if (hlEnd <= hlStart || uw < 1.0)
                    continue;
                const qreal ux = _leftMargin + hlStart * _fontWidth + 1;
                const qreal baseY = _topMargin + _fontHeight * line + _fontAscent + _lineSpacing;
                const qreal uy = baseY + hoverUnderlineOffset;
                const int cc = qBound(0, hlStart, _columns - 1);
                const QColor uc = _image[loc(cc, line)].foregroundColor.color(_colorTable);
                QSGRectangleNode* un = nullptr;
                if (bgCursor < (int)gl.bgPool.size()) {
                    un = gl.bgPool[bgCursor];
                } else if ((un = win->createRectangleNode())) {
                    gl.bgPool.push_back(un);
                }
                if (un) {
                    un->setColor(uc);
                    un->setRect(QRectF(ux, uy, uw, 1.0));
                    container->appendChildNode(un);
                    bgCursor++;
                }
            }
        }

        // --- Parked (unused) pool tail for this line (NO leak, NO residue) ---
        // Pool entries [cursor, size) were NOT used this frame. They are ALREADY
        // out of the tree (removeAllChildNodes() at the top detached them) and we
        // keep ownership via gl.bgPool/gl.textPool for reuse next frame. We only
        // clear() parked TEXT nodes so they hold no stale glyph geometry — both to
        // free that memory between frames and so any future reuse starts clean
        // regardless of ordering. (Parked rect nodes hold negligible geometry.)
        for (int i = textCursor; i < (int)gl.textPool.size(); ++i)
            gl.textPool[i]->clear();
        gl.usedBg = bgCursor;
        gl.usedText = textCursor;
    }
}

// The node the line containers go in: a clip node in a panned item, whose lines
// run past its sides, and the root in any other, which is then built as if
// there were no panning. QQuickItem::clip would not do: PreprocessedTerminal
// draws the item through a ShaderEffectSource that takes in the margin around
// it, and that leaves the clip of its source item out.
QSGNode *TerminalDisplay::updateGpuClip(QSGNode *root)
{
    const bool panned = _panRange > 0;
    if (panned != (_gpuClipNode != nullptr)) {
        QSGClipNode *oldClip = _gpuClipNode;
        _gpuClipNode = nullptr;
        if (panned) {
            _gpuClipNode = new QSGClipNode();
            _gpuClipNode->setFlag(QSGNode::OwnedByParent, true);
            _gpuClipNode->setFlag(QSGNode::OwnsGeometry, true);
            _gpuClipNode->setIsRectangular(true);
            _gpuClipNode->setGeometry(new QSGGeometry(QSGGeometry::defaultAttributes_Point2D(), 4));
            root->appendChildNode(_gpuClipNode);
        }
        // The containers are moved, with their pools, not made again.
        QSGNode *from = oldClip ? static_cast<QSGNode *>(oldClip) : root;
        QSGNode *to = _gpuClipNode ? static_cast<QSGNode *>(_gpuClipNode) : root;
        for (GpuLine& gl : _gpuLineNodes) {
            if (gl.container) {
                from->removeChildNode(gl.container);
                to->appendChildNode(gl.container);
            }
        }
        if (oldClip) {
            root->removeChildNode(oldClip);
            delete oldClip;
        }
    }
    if (!_gpuClipNode)
        return root;

    const QRectF rect(QPointF(0, 0), QSizeF(size()));
    if (_gpuClipNode->clipRect() != rect) {
        QSGGeometry::updateRectGeometry(_gpuClipNode->geometry(), rect);
        _gpuClipNode->setClipRect(rect);
        _gpuClipNode->markDirty(QSGNode::DirtyGeometry);
    }
    return _gpuClipNode;
}

QSize TerminalDisplay::size() const
{
    return QSize(this->width(), this->height());
}

void TerminalDisplay::setSession(KSession * session)
{
    if (m_session != session) {
//        qDebug() << "SetSession called";
//        if (m_session)
//            m_session->removeView(this);

        m_session = session;

            connect(this, SIGNAL(copyAvailable(bool)),
                    m_session, SLOT(selectionChanged(bool)));
            connect(this, SIGNAL(termGetFocus()),
                    m_session, SIGNAL(termGetFocus()));
            connect(this, SIGNAL(termLostFocus()),
                    m_session, SIGNAL(termLostFocus()));
        connect(this, SIGNAL(keyPressedSignal(QKeyEvent *, bool)),
                m_session, SIGNAL(termKeyPressed(QKeyEvent *, bool)));

        m_session->addView(this);

        connect(m_session, &KSession::promptSourcesChanged, this, &TerminalDisplay::takePromptSources);
        takePromptSources();

        setRandomSeed(m_session->getRandomSeed());
        update();
        emit sessionChanged();
    }
}

void TerminalDisplay::takePromptSources()
{
    _promptTagFinder.setSources(m_session ? m_session->promptSources() : QVector<PromptSource>());
    updatePromptTags();
}

// What QML draws the "from <device>" tags from: for each device prompt with a
// row on view, the device's name and every row of the prompt -- its top `y`, the
// `free` x after its last character, and whether it is `shown` -- the same for
// the line `below` it (null when there is none), with the `right` end of the
// rows and their `height`, all in this item's pixels. QML sets a tag at the
// right end of the first row with room for it, else of the line below, else of
// the last row, as it alone knows how wide the tag is; the rows that are not
// shown keep that choice from changing as the prompt scrolls.
void TerminalDisplay::updatePromptTags()
{
    QVariantList tags;
    if (_screenWindow && _screenWindow->screen() && _promptTagFinder.hasDeviceSources()) {
        const int top = _screenWindow->currentLine();
        _promptTagFinder.scan(_screenWindow->screen(), qMax(0, top - PromptTagFinder::kMaxPromptRows));
        const QPoint origin = contentsRect().topLeft();
        const int columns = qMax(1, qMin(_columns, _screenWindow->windowColumns()));
        const int right = origin.x() + _leftMargin + columns * _fontWidth;
        for (const PromptTag &tag : _promptTagFinder.tags()) {
            const int first = tag.line - top;
            if (first + int(tag.ends.size()) <= 0 || first >= _usedLines)
                continue;   // no row of it on view
            QVariantList rows;
            for (int i = 0; i < tag.ends.size(); ++i) {
                const int row = first + i;
                rows.append(QVariantMap{
                    {QStringLiteral("y"), origin.y() + _topMargin + row * _fontHeight},
                    {QStringLiteral("free"), origin.x() + _leftMargin + qMin(tag.ends[i], columns) * _fontWidth},
                    {QStringLiteral("shown"), row >= 0 && row < _usedLines},
                });
            }
            QVariant below;   // the line under the prompt, for a tag none of its rows has room for
            if (tag.below >= 0) {
                const int row = first + int(tag.ends.size());
                below = QVariantMap{
                    {QStringLiteral("y"), origin.y() + _topMargin + row * _fontHeight},
                    {QStringLiteral("free"), origin.x() + _leftMargin + qMin(tag.below, columns) * _fontWidth},
                    {QStringLiteral("shown"), row >= 0 && row < _usedLines},
                };
            }
            tags.append(QVariantMap{
                {QStringLiteral("name"), tag.deviceName},
                {QStringLiteral("rows"), rows},
                {QStringLiteral("below"), below},
                {QStringLiteral("right"), right},
                {QStringLiteral("height"), _fontHeight},
            });
        }
    }
    if (tags != _promptTags) {
        _promptTags = tags;
        emit promptTagsChanged();
    }
}


KSession* TerminalDisplay::getSession()
{
    return m_session;
}

QStringList TerminalDisplay::availableColorSchemes()
{
    QStringList ret;
    foreach (const ColorScheme* cs, ColorSchemeManager::instance()->allColorSchemes())
        ret.append(cs->name());
    return ret;
}

void TerminalDisplay::setColorScheme(const QString &name)
{
    if ( name != _colorScheme ) {
        const ColorScheme *cs;
        // avoid legacy (int) solution
        if (!availableColorSchemes().contains(name))
            cs = ColorSchemeManager::instance()->defaultColorScheme();
        else
            cs = ColorSchemeManager::instance()->findColorScheme(name);

        if (! cs)
        {
            qDebug() << "Cannot load color scheme: " << name;
            return;
        }

        ColorEntry table[TABLE_COLORS];
        cs->getColorTable(table);
        setColorTable(table);

        setFillColor(cs->backgroundColor());
        _colorScheme = name;

        // Re-apply the default color overrides (if enabled) so a scheme
        // reload doesn't clobber the profile "Font color" and "Background" for
        // preserveAnsiColors profiles.
        if (_defaultForegroundEnabled)
            applyDefaultColorOverrides();

        emit colorSchemeChanged();
    }
}

bool TerminalDisplay::defaultForegroundColorEnabled() const
{
    return _defaultForegroundEnabled;
}

void TerminalDisplay::setDefaultForegroundColorEnabled(bool enabled)
{
    if (_defaultForegroundEnabled == enabled)
        return;
    _defaultForegroundEnabled = enabled;
    applyDefaultColorOverrides();
    emit defaultForegroundColorChanged();
}

QColor TerminalDisplay::defaultForegroundColor() const
{
    return _defaultForegroundColor;
}

void TerminalDisplay::setDefaultForegroundColor(const QColor &color)
{
    if (_defaultForegroundColor == color)
        return;
    _defaultForegroundColor = color;
    applyDefaultColorOverrides();
    emit defaultForegroundColorChanged();
}

QColor TerminalDisplay::defaultBackgroundColor() const
{
    return _defaultBackgroundColor;
}

void TerminalDisplay::setDefaultBackgroundColor(const QColor &color)
{
    if (_defaultBackgroundColor == color)
        return;
    _defaultBackgroundColor = color;
    applyDefaultColorOverrides();
    emit defaultBackgroundColorChanged();
}

// Apply or clear the overrides of the default foreground (uncolored text) and
// background against color-table indexes DEFAULT_FORE_COLOR and
// DEFAULT_BACK_COLOR.  Explicit ANSI/256/truecolor cells are unaffected.
void TerminalDisplay::applyDefaultColorOverrides()
{
    const bool fore = _defaultForegroundEnabled && _defaultForegroundColor.isValid();
    const bool back = _defaultForegroundEnabled && _defaultBackgroundColor.isValid();
    if (fore)
        setForegroundColor(_defaultForegroundColor);
    if (back) {
        setBackgroundColor(_defaultBackgroundColor);
        setFillColor(_defaultBackgroundColor);
    }
    if (fore && back)
        return;

    // Disabled (or invalid): restore the active color scheme's own.
    // Re-resolve the scheme so it is authoritative; if no scheme is set
    // yet, leave the table as-is (next setColorScheme() establishes it).
    if (_colorScheme.isEmpty())
        return;

    const ColorScheme *cs = nullptr;
    if (availableColorSchemes().contains(_colorScheme))
        cs = ColorSchemeManager::instance()->findColorScheme(_colorScheme);
    if (!cs)
        cs = ColorSchemeManager::instance()->defaultColorScheme();
    if (cs) {
        ColorEntry table[TABLE_COLORS];
        cs->getColorTable(table);
        if (!fore)
            setForegroundColor(table[DEFAULT_FORE_COLOR].color);
        if (!back) {
            setBackgroundColor(table[DEFAULT_BACK_COLOR].color);
            setFillColor(cs->backgroundColor());
        }
    }
}

bool TerminalDisplay::keyboardCursorColorEnabled() const
{
    return _keyboardCursorColorEnabled;
}

void TerminalDisplay::setKeyboardCursorColorEnabled(bool enabled)
{
    if (_keyboardCursorColorEnabled == enabled)
        return;
    _keyboardCursorColorEnabled = enabled;
    applyKeyboardCursorColor();
    emit keyboardCursorColorChanged();
}

void TerminalDisplay::setKeyboardCursorColorQml(const QColor &color)
{
    if (_keyboardCursorColorValue == color)
        return;
    _keyboardCursorColorValue = color;
    applyKeyboardCursorColor();
    emit keyboardCursorColorChanged();
}

// Force the cursor color when enabled, otherwise restore the default
// "use character foreground" behavior (invalid _cursorColor).
void TerminalDisplay::applyKeyboardCursorColor()
{
    if (_keyboardCursorColorEnabled && _keyboardCursorColorValue.isValid())
        setKeyboardCursorColor(false, _keyboardCursorColorValue);
    else
        setKeyboardCursorColor(true, QColor());
    update();
}

QString TerminalDisplay::colorScheme() const
{
    return _colorScheme;
}

void TerminalDisplay::simulateKeyPress(int key, int modifiers, bool pressed, quint32 nativeScanCode, const QString &text)
{
    Q_UNUSED(nativeScanCode);
    QEvent::Type type = pressed ? QEvent::KeyPress : QEvent::KeyRelease;
    QKeyEvent event = QKeyEvent(type, key, (Qt::KeyboardModifier) modifiers, text);
    keyPressedSignal(&event, false);
}

void TerminalDisplay::simulateKeySequence(const QKeySequence &keySequence)
{
    for (int i = 0; i < keySequence.count(); ++i) {
        const Qt::Key key = Qt::Key(keySequence[i] & ~Qt::KeyboardModifierMask);
        const Qt::KeyboardModifiers modifiers = Qt::KeyboardModifiers(keySequence[i] & Qt::KeyboardModifierMask);
        QKeyEvent eventPress = QKeyEvent(QEvent::KeyPress, key, modifiers, "");
        keyPressedSignal(&eventPress, false);
    }
}

void TerminalDisplay::simulateWheel(int x, int y, int buttons, int modifiers, QPointF angleDelta){
    QPoint anglePoint(0, static_cast<int>(angleDelta.y()));
    QWheelEvent event(QPointF(x, y), QPointF(x, y), QPoint(), anglePoint,
                      Qt::MouseButtons(buttons), Qt::KeyboardModifiers(modifiers),
                      Qt::NoScrollPhase, false);
    wheelEvent(&event);
}

void TerminalDisplay::simulateMouseMove(int x, int y, int button, int buttons, int modifiers){
    QMouseEvent event(QEvent::MouseMove, QPointF(x, y),(Qt::MouseButton) button, (Qt::MouseButtons) buttons, (Qt::KeyboardModifiers) modifiers);
    mouseMoveEvent(&event);
}

void TerminalDisplay::simulateMousePress(int x, int y, int button, int buttons, int modifiers){
    QMouseEvent event(QEvent::MouseButtonPress, QPointF(x, y),(Qt::MouseButton) button, (Qt::MouseButtons) buttons, (Qt::KeyboardModifiers) modifiers);
    mousePressEvent(&event);
}

void TerminalDisplay::simulateMouseRelease(int x, int y, int button, int buttons, int modifiers){
    QMouseEvent event(QEvent::MouseButtonRelease, QPointF(x, y),(Qt::MouseButton) button, (Qt::MouseButtons) buttons, (Qt::KeyboardModifiers) modifiers);
    mouseReleaseEvent(&event);
}

void TerminalDisplay::simulateMouseDoubleClick(int x, int y, int button, int buttons, int modifiers){
    QMouseEvent event(QEvent::MouseButtonDblClick, QPointF(x, y),(Qt::MouseButton) button, (Qt::MouseButtons) buttons, (Qt::KeyboardModifiers) modifiers);
    mouseDoubleClickEvent(&event);
}

QSize TerminalDisplay::getTerminalSize()
{
    return QSize(_lines, _columns);
}

bool TerminalDisplay::getUsesMouse()
{
    return !usesMouse();
}

int TerminalDisplay::getScrollbarValue()
{
    return _scrollBar->value();
}

int TerminalDisplay::getScrollbarMaximum()
{
    return _scrollBar->maximum();
}

int TerminalDisplay::getScrollbarMinimum()
{
    return _scrollBar->minimum();
}

QSize TerminalDisplay::getFontMetrics()
{
    return QSize(_fontWidth, _fontHeight);
}

void TerminalDisplay::setFullCursorHeight(bool val)
{
    if ( m_full_cursor_height != val ) {
        m_full_cursor_height = val;
        emit fullCursorHeightChanged();
    }
}

bool TerminalDisplay::fullCursorHeight() const
{
    return m_full_cursor_height;
}

void TerminalDisplay::itemChange(ItemChange change, const ItemChangeData & value)
{
    switch (change) {
    case QQuickItem::ItemVisibleHasChanged:
        if (value.boolValue && _screenWindow) {
            // Only the current tab is allowed to drive PTY size from QML item
            // visibility/geometry. Background StackLayout items can receive
            // transient widths during restore and tab switches.
            if (_sessionSizeActive) {
                emitCurrentSizeIfActive();
                scheduleVisibleRepaint();
            }
        }
        break;
    case QQuickItem::ItemSceneChange:
        // In another window (a tab moved there) the item is drawn on a node
        // made anew, which holds none of the picture: painted for the cursor's
        // blink alone, it would show the cursor and nothing else.
        if (value.window)
            update();
        break;
    default:
        break;
    }

    QQuickPaintedItem::itemChange(change, value);
}

ScrollBar::ScrollBar(QObject* parent) : QObject(parent) {}

void ScrollBar::setRange(int min, int max)
{
    m_minimum = min;
    m_maximum = max;
    if (m_value < m_minimum) m_value = m_minimum;
    if (m_value > m_maximum) m_value = m_maximum;
}

void ScrollBar::setSingleStep(int step)
{
    m_singleStep = step;
}

void ScrollBar::setPageStep(int step)
{
    m_pageStep = step;
}

void ScrollBar::setValue(int value)
{
    int newVal = qBound(m_minimum, value, m_maximum);
    if (newVal != m_value) {
        m_value = newVal;
        emit valueChanged(m_value);
    }
}

int ScrollBar::value() const { return m_value; }
int ScrollBar::minimum() const { return m_minimum; }
int ScrollBar::maximum() const { return m_maximum; }

bool ScrollBar::isHidden() const { return m_hidden; }
void ScrollBar::hide() { m_hidden = true; }
void ScrollBar::show() { m_hidden = false; }
void ScrollBar::setVisible(bool vis) { m_hidden = !vis; }

int ScrollBar::width() const { return m_width; }
QSize ScrollBar::sizeHint() const { return QSize(m_width, m_height); }
void ScrollBar::resize(int w, int h) { m_width = w; m_height = h; }
void ScrollBar::move(const QPoint&) {}

void ScrollBar::setCursor(Qt::CursorShape) {}
void ScrollBar::setPalette(const QPalette&) {}
void ScrollBar::setAutoFillBackground(bool) {}
void ScrollBar::setAttribute(Qt::WidgetAttribute) {}
bool ScrollBar::underMouse() const { return false; }
void ScrollBar::handleEvent(QEvent* event)
{
    auto *wheel = dynamic_cast<QWheelEvent*>(event);
    if (!wheel) {
        return;
    }

    // Prefer pixelDelta for smooth/trackpad scrolling, fall back to angleDelta
    int deltaY = wheel->pixelDelta().y();
    if (deltaY == 0) {
        deltaY = wheel->angleDelta().y();
    }
    if (deltaY == 0) {
        return;
    }

    // Qt uses positive delta for scrolling up (towards the user), which is a
    // smaller scrollbar value.
    const int steps = deltaY / 120; // 120 == 15 deg * 8
    int stepCount = steps != 0 ? steps : (deltaY > 0 ? 1 : -1);

    int increment = m_singleStep * stepCount;
    if (wheel->modifiers() & Qt::ControlModifier) {
        increment = (m_pageStep ? m_pageStep : m_singleStep) * stepCount;
    }

    setValue(m_value - increment);
    wheel->accept();
}

//#include "TerminalDisplay.moc"
