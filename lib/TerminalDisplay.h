/*
    Copyright 2007-2008 by Robert Knight <robertknight@gmail.com>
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

#ifndef TERMINALDISPLAY_H
#define TERMINALDISPLAY_H

// Qt
#include <QColor>
#include <QElapsedTimer>
#include <QPointer>
#include <QQuickPaintedItem>
#include <QString>
#include <QObject>
#include <QSize>
#include <QHash>
#include <QVariantMap>

// C++
#include <array>
#include <functional>
#include <list>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

// Konsole
#include "Filter.h"
#include "Character.h"
#include "PromptSourceTags.h"
#include "qtermwidget.h"
//#include "konsole_export.h"
#define KONSOLEPRIVATE_EXPORT

// QMLTermWidget
#include "ksession.h"
#include "ColorScheme.h"

class QDrag;
class QDragEnterEvent;
class QDropEvent;
class QLabel;
class QTimer;
class QEvent;
class QGridLayout;
class QKeyEvent;
class QTimerEvent;
class QWidget;
class QSGNode; // GPU text-rendering scaffold (Phase 1)
class QSGClipNode;      // GPU text-rendering: the sides of a panned item
class QSGRectangleNode; // GPU text-rendering scaffold (Phase 1): explicit bg node handle
class QSGTextNode;      // GPU text-rendering (Phase 2a): per-line glyph-run node
class QTextLayout;      // GPU text-rendering (Phase 2b): cached shaped layout

//class KMenu;

namespace Konsole
{

    enum MotionAfterPasting
    {
        // No move screenwindow after pasting
        NoMoveScreenWindow = 0,
        // Move start of screenwindow after pasting
        MoveStartScreenWindow = 1,
        // Move end of screenwindow after pasting
        MoveEndScreenWindow = 2
    };

    enum BackgroundMode {
        None,
        Stretch,
        Zoom,
        Fit,
        Center
    };

extern unsigned short vt100_graphics[32];

class ScreenWindow;
class ScrollBar;

/**
 * A widget which displays output from a terminal emulation and sends input keypresses and mouse activity
 * to the terminal.
 *
 * When the terminal emulation receives new output from the program running in the terminal,
 * it will update the display by calling updateImage().
 *
 * TODO More documentation
 */
class KONSOLEPRIVATE_EXPORT TerminalDisplay : public QQuickPaintedItem
{
   Q_OBJECT
   Q_PROPERTY(KSession* session         READ getSession      WRITE setSession     NOTIFY sessionChanged          )
   Q_PROPERTY(QFont font                READ getVTFont       WRITE setVTFont      NOTIFY vtFontChanged           )
   Q_PROPERTY(QString colorScheme       READ colorScheme     WRITE setColorScheme NOTIFY colorSchemeChanged      )
   Q_PROPERTY(bool defaultForegroundColorEnabled READ defaultForegroundColorEnabled WRITE setDefaultForegroundColorEnabled NOTIFY defaultForegroundColorChanged)
   Q_PROPERTY(QColor defaultBackgroundColor READ defaultBackgroundColor WRITE setDefaultBackgroundColor NOTIFY defaultBackgroundColorChanged)
   Q_PROPERTY(QColor defaultForegroundColor READ defaultForegroundColor WRITE setDefaultForegroundColor NOTIFY defaultForegroundColorChanged)
   Q_PROPERTY(bool keyboardCursorColorEnabled READ keyboardCursorColorEnabled WRITE setKeyboardCursorColorEnabled NOTIFY keyboardCursorColorChanged)
   Q_PROPERTY(QColor keyboardCursorColor READ keyboardCursorColor WRITE setKeyboardCursorColorQml NOTIFY keyboardCursorColorChanged)
   Q_PROPERTY(QSize terminalSize        READ getTerminalSize                      NOTIFY changedContentSizeSignal)
   Q_PROPERTY(int lineSpacing           READ lineSpacing     WRITE setLineSpacing NOTIFY lineSpacingChanged      )
   Q_PROPERTY(bool sessionSizeActive    READ sessionSizeActive WRITE setSessionSizeActive NOTIFY sessionSizeActiveChanged)
   Q_PROPERTY(bool backgroundSizeActive READ backgroundSizeActive WRITE setBackgroundSizeActive NOTIFY backgroundSizeActiveChanged)
   Q_PROPERTY(bool onlooker             READ onlooker        WRITE setOnlooker    NOTIFY onlookerChanged         )
   // The session's own size, as columns by lines, which an onlooker takes as
   // its own by being as large as it needs.
   Q_PROPERTY(QSize sessionSize         READ sessionSize                          NOTIFY sessionSizeChanged      )
   Q_PROPERTY(bool terminalUsesMouse    READ getUsesMouse                         NOTIFY usesMouseChanged        )
   Q_PROPERTY(int lines                 READ lines                                NOTIFY changedContentSizeSignal)
   Q_PROPERTY(int columns               READ columns                              NOTIFY changedContentSizeSignal)
   Q_PROPERTY(int scrollbarCurrentValue READ getScrollbarValue                    NOTIFY scrollbarParamsChanged  )
   Q_PROPERTY(int scrollbarMaximum      READ getScrollbarMaximum                  NOTIFY scrollbarParamsChanged  )
   Q_PROPERTY(int scrollbarMinimum      READ getScrollbarMinimum                  NOTIFY scrollbarParamsChanged  )
   Q_PROPERTY(QSize fontMetrics         READ getFontMetrics                       NOTIFY changedFontMetricSignal )
   // The fewest columns the terminal has, 0 for as many as fit. In an item too
   // narrow for them the terminal keeps them at the same text size and the item
   // shows part of their width: panOffset pixels are out of view on the left,
   // of the panRange that do not fit (0 when all of them do).
   Q_PROPERTY(int minimumColumns        READ minimumColumns  WRITE setMinimumColumns NOTIFY minimumColumnsChanged)
   Q_PROPERTY(int panOffset             READ panOffset                            NOTIFY panChanged              )
   Q_PROPERTY(int panRange              READ panRange                             NOTIFY panChanged              )

   Q_PROPERTY(bool enableBold           READ getBoldIntense   WRITE setBoldIntense NOTIFY boldIntenseChanged )
   Q_PROPERTY(bool enableItalic         READ getItalicEnabled WRITE setItalicEnabled NOTIFY italicEnabledChanged )
   // PER-INSTANCE low-resolution (retro) flag, bound from QML to the profile's
   // FontManager.lowResolutionFont — the SAME signal that drives the ¼-res
   // ShaderEffectSource capture (PreprocessedTerminal.qml textureResolutionScale).
   // Used ONLY to pick the renderer per pane: GPU (distance-field) text is chosen
   // iff gpuTextEnabled() && !lowResolutionFont, so the GPU path runs only when the
   // capture is full-res (crisp profiles). Retro profiles (¼-res capture) stay on
   // the legacy QPainter path, where downscaling the software-rasterized glyphs
   // gives the intended low-res look. The setter re-triggers updatePaintNode() so a
   // LIVE profile switch performs the node-family swap. NOT static — each pane has
   // its own value and may change it at runtime. See updatePaintNode().
   Q_PROPERTY(bool lowResolutionFont    READ lowResolutionFont WRITE setLowResolutionFont NOTIFY lowResolutionFontChanged )
   Q_PROPERTY(bool fullCursorHeight     READ fullCursorHeight WRITE setFullCursorHeight NOTIFY fullCursorHeightChanged)
   Q_PROPERTY(bool blinkingCursor       READ blinkingCursor   WRITE setBlinkingCursor NOTIFY blinkingCursorStateChanged)
   Q_PROPERTY(int keyboardCursorShape   READ keyboardCursorShapeInt WRITE setKeyboardCursorShapeInt NOTIFY keyboardCursorShapeChanged)
   Q_PROPERTY(QString cursorCharacter   READ cursorCharacter  WRITE setCursorCharacter NOTIFY cursorCharacterChanged)
   Q_PROPERTY(bool antialiasText        READ antialias       WRITE setAntialias)
   Q_PROPERTY(QStringList availableColorSchemes READ availableColorSchemes NOTIFY availableColorSchemesChanged)
   Q_PROPERTY(bool useFBORendering      READ useFBORendering WRITE setUseFBORendering)
   // The prompts a paired device typed to Claude Code, where they are on view:
   // what the "from <device>" tags are drawn from (see updatePromptTags()).
   Q_PROPERTY(QVariantList promptTags   READ promptTags                           NOTIFY promptTagsChanged       )
   // The colors of text that has none of its own, for something drawn over
   // the text to look like it.
   Q_PROPERTY(QColor plainForegroundColor READ plainForegroundColor               NOTIFY plainColorsChanged      )
   Q_PROPERTY(QColor plainBackgroundColor READ plainBackgroundColor               NOTIFY plainColorsChanged      )

public:
    /** Constructs a new terminal display widget with the specified parent. */
    TerminalDisplay(QQuickItem *parent=0);
    virtual ~TerminalDisplay();

    /** True while this view, hidden in a tab that is not shown but sized like
     *  the shown one, sets its session's size (Session::updateTerminalSize). */
    bool backgroundSizeActive() const { return _backgroundSizeActive; }
    void setBackgroundSizeActive(bool active);

    /** True for one more view of a session that another view shows: it never
     *  sets the session's size, whatever its own, nor holds a resize of it
     *  back (Session::updateTerminalSize). Set before the session is. */
    bool onlooker() const { return _onlooker; }
    void setOnlooker(bool onlooker);
    QSize sessionSize() const;

    /** Returns the terminal color palette used by the display. */
    const ColorEntry* colorTable() const;
    /** Sets the terminal color palette used by the display. */
    void setColorTable(const ColorEntry table[]);
    /**
     * Sets the seed used to generate random colors for the display
     * (in color schemes that support them).
     */
    void setRandomSeed(uint seed);
    /**
     * Returns the seed used to generate random colors for the display
     * (in color schemes that support them).
     */
    uint randomSeed() const;

    /** Sets the opacity of the terminal display. */
    void setOpacity(qreal opacity);

    /** 
     * This enum describes the location where the scroll bar is positioned in the display widget.
     */
    enum ScrollBarPosition 
    { 
        /** Do not show the scroll bar. */
        NoScrollBar=0, 
        /** Show the scroll bar on the left side of the display. */
        ScrollBarLeft=1, 
        /** Show the scroll bar on the right side of the display. */
        ScrollBarRight=2 
    };
    /** Sets the background image of the terminal display. */
    void setBackgroundImage(const QString& backgroundImage);

    /** Sets the background image mode of the terminal display. */
    void setBackgroundMode(BackgroundMode mode);

    /**
     * Specifies whether the terminal display has a vertical scroll bar, and if so whether it
     * is shown on the left or right side of the display.
     */
    void setScrollBarPosition(QTermWidget::ScrollBarPosition position);

    /**
     * Sets the current position and range of the display's scroll bar.
     *
     * @param cursor The position of the scroll bar's thumb.
     * @param lines The maximum value of the scroll bar.
     */
    void setScroll(int cursor, int lines);

    /**
     * Scroll to the bottom of the terminal (reset scrolling).
     */
    void scrollToEnd();

    /**
     * Returns the display's filter chain.  When the image for the display is updated,
     * the text is passed through each filter in the chain.  Each filter can define
     * hotspots which correspond to certain strings (such as URLs or particular words).
     * Depending on the type of the hotspots created by the filter ( returned by Filter::Hotspot::type() )
     * the view will draw visual cues such as underlines on mouse-over for links or translucent
     * rectangles for markers.
     *
     * To add a new filter to the view, call:
     *      viewWidget->filterChain()->addFilter( filterObject );
     */
    FilterChain* filterChain() const;

    /**
     * Updates the filters in the display's filter chain.  This will cause
     * the hotspots to be updated to match the current image.
     *
     * WARNING:  This function can be expensive depending on the
     * image size and number of filters in the filterChain()
     *
     * TODO - This API does not really allow efficient usage.  Revise it so
     * that the processing can be done in a better way.
     *
     * eg:
     *      - Area of interest may be known ( eg. mouse cursor hovering
     *      over an area )
     */
    void processFilters();

    /**
     * If a debounced filter pass is pending (scheduled by updateImage() after
     * an output flush but not yet run), run it synchronously now and cancel the
     * timer. Cheap no-op when nothing is pending. Must be called by every code
     * path that reads hotspots (hover, click, context menu, file-open) so a
     * consumer never sees stale URL/path hotspots.
     */
    void flushPendingFilters();

    /**
     * Returns a list of menu actions created by the filters for the content
     * at the given @p position.
     */
    QList<QAction*> filterActions(const QPoint& position);

    /** Returns true if the cursor is set to blink or false otherwise. */
    bool blinkingCursor() { return _hasBlinkingCursor; }
    /** Specifies whether or not the cursor blinks. */
    void setBlinkingCursor(bool blink);

    /** Specifies whether or not text can blink. */
    void setBlinkingTextEnabled(bool blink);

    void setCtrlDrag(bool enable) { _ctrlDrag=enable; }
    bool ctrlDrag() { return _ctrlDrag; }

    /**
     *  This enum describes the methods for selecting text when
      *  the user triple-clicks within the display.
      */
    enum TripleClickMode
    {
        /** Select the whole line underneath the cursor. */
        SelectWholeLine,
        /** Select from the current cursor position to the end of the line. */
        SelectForwardsFromCursor
    };
    /** Sets how the text is selected when the user triple clicks within the display. */
    void setTripleClickMode(TripleClickMode mode) { _tripleClickMode = mode; }
    /** See setTripleClickSelectionMode() */
    TripleClickMode tripleClickMode() { return _tripleClickMode; }

    void setLineSpacing(uint);
    void setMargin(int);

    int margin() const;
    uint lineSpacing() const;

    void emitSelection(bool useXselection,bool appendReturn);

    /** change and wrap text corresponding to paste mode **/
    void bracketText(QString& text) const;

    /**
     * Sets the shape of the keyboard cursor.  This is the cursor drawn
     * at the position in the terminal where keyboard input will appear.
     *
     * In addition the terminal display widget also has a cursor for
     * the mouse pointer, which can be set using the QWidget::setCursor()
     * method.
     *
     * Defaults to BlockCursor
     */
    void setKeyboardCursorShape(QTermWidget::KeyboardCursorShape shape);
    /**
     * Returns the shape of the keyboard cursor.  See setKeyboardCursorShape()
     */
    QTermWidget::KeyboardCursorShape keyboardCursorShape() const;

    int keyboardCursorShapeInt() const;
    void setKeyboardCursorShapeInt(int shape);
    QString cursorCharacter() const;
    void setCursorCharacter(const QString &ch);

    /**
     * Sets the color used to draw the keyboard cursor.
     *
     * The keyboard cursor defaults to using the foreground color of the character
     * underneath it.
     *
     * @param useForegroundColor If true, the cursor color will change to match
     * the foreground color of the character underneath it as it is moved, in this
     * case, the @p color parameter is ignored and the color of the character
     * under the cursor is inverted to ensure that it is still readable.
     * @param color The color to use to draw the cursor.  This is only taken into
     * account if @p useForegroundColor is false.
     */
    void setKeyboardCursorColor(bool useForegroundColor , const QColor& color);

    /**
     * Returns the color of the keyboard cursor, or an invalid color if the keyboard
     * cursor color is set to change according to the foreground color of the character
     * underneath it.
     */
    QColor keyboardCursorColor() const;

    /**
     * Returns the number of lines of text which can be displayed in the widget.
     *
     * This will depend upon the height of the widget and the current font.
     * See fontHeight()
     */
    int  lines()   { return _lines;   }
    /**
     * Returns the number of characters of text which can be displayed on
     * each line in the widget.
     *
     * This will depend upon the width of the widget and the current font.
     * See fontWidth()
     */
    int  columns() { return _columns; }

    /**
     * Returns the height of the characters in the font used to draw the text in the display.
     */
    int  fontHeight()   { return _fontHeight;   }
    /**
     * Returns the width of the characters in the display.
     * This assumes the use of a fixed-width font.
     */
    int  fontWidth()    { return _fontWidth; }

    void setSize(int cols, int lins);
    void setFixedSize(int cols, int lins);
    void setScreenWindowResizeFrozen(bool frozen);
    bool screenWindowResizeFrozen() const { return _screenWindowResizeFrozen; }
    void applyCurrentScreenWindowSize();

    // reimplemented
    QSize sizeHint() const;

    /**
     * Sets which characters, in addition to letters and numbers,
     * are regarded as being part of a word for the purposes
     * of selecting words in the display by double clicking on them.
     *
     * The word boundaries occur at the first and last characters which
     * are either a letter, number, or a character in @p wc
     *
     * @param wc An array of characters which are to be considered parts
     * of a word ( in addition to letters and numbers ).
     */
    void setWordCharacters(const QString& wc);
    /**
     * Returns the characters which are considered part of a word for the
     * purpose of selecting words in the display with the mouse.
     *
     * @see setWordCharacters()
     */
    QString wordCharacters() { return _wordCharacters; }

    /**
     * Sets the type of effect used to alert the user when a 'bell' occurs in the
     * terminal session.
     *
     * The terminal session can trigger the bell effect by calling bell() with
     * the alert message.
     */
    void setBellMode(int mode);
    /**
     * Returns the type of effect used to alert the user when a 'bell' occurs in
     * the terminal session.
     *
     * See setBellMode()
     */
    int bellMode() { return _bellMode; }

    /**
     * This enum describes the different types of sounds and visual effects which
     * can be used to alert the user when a 'bell' occurs in the terminal
     * session.
     */
    enum BellMode
    {
        /** A system beep. */
        SystemBeepBell=0,
        /**
         * KDE notification.  This may play a sound, show a passive popup
         * or perform some other action depending on the user's settings.
         */
        NotifyBell=1,
        /** A silent, visual bell (eg. inverting the display's colors briefly) */
        VisualBell=2,
        /** No bell effects */
        NoBell=3
    };

    void setSelection(const QString &t);

    /**
     * Reimplemented.  Has no effect.  Use setVTFont() to change the font
     * used to draw characters in the display.
     */
    virtual void setFont(const QFont &);

    /** Returns the font used to draw characters in the display */
    QFont getVTFont() { return font(); }

    /**
     * Sets the font used to draw the display.  Has no effect if @p font
     * is larger than the size of the display itself.
     */
    void setVTFont(const QFont& font);

    /**
     * Specified whether anti-aliasing of text in the terminal display
     * is enabled or not.  Defaults to enabled.
     */
    static void setAntialias( bool antialias ) { _antialiasText = antialias; }
    /**
     * Returns true if anti-aliasing of text in the terminal is enabled.
     */
    static bool antialias()                 { return _antialiasText;   }

    /**
     * Sets whether to use FramebufferObject rendering (true) or Image rendering (false).
     * FramebufferObject is GPU-based and more performant.
     * Image rendering is CPU-based and causes higher CPU usage, but can solve rendering issues.
     */
    void setUseFBORendering(bool useFBO) { 
        _useFBORendering = useFBO;
        QQuickPaintedItem::RenderTarget target = useFBO ?
            QQuickPaintedItem::FramebufferObject : QQuickPaintedItem::Image;

        QQuickPaintedItem::setRenderTarget(target);
    }

    /**
     * Returns true if using FramebufferObject rendering, false if using Image.
     */
    bool useFBORendering() const { return _useFBORendering; }

    /**
     * Specify whether line chars should be drawn by ourselves or left to
     * underlying font rendering libraries.
     */
    void setDrawLineChars(bool drawLineChars) { _drawLineChars = drawLineChars; }

    /**
     * Specifies whether characters with intense colors should be rendered
     * as bold. Defaults to true.
     */
    void setBoldIntense(bool value);
    /**
     * Returns true if characters with intense colors are rendered in bold.
     */
    bool getBoldIntense() { return _boldIntense; }

    /**
     * Specifies whether italic text rendering is allowed. Defaults to true.
     */
    void setItalicEnabled(bool value);
    /**
     * Returns true if italic text rendering is allowed.
     */
    bool getItalicEnabled() { return _italicEnabled; }

    /**
     * Per-instance low-resolution (retro) flag. When true, this pane is captured
     * at ¼ resolution by its ShaderEffectSource and must render with the legacy
     * QPainter path; when false (crisp profile) the GPU distance-field text path
     * is eligible. See the lowResolutionFont Q_PROPERTY and updatePaintNode().
     */
    bool lowResolutionFont() const { return _lowResolutionFont; }
    void setLowResolutionFont(bool value);

    /**
     * Sets whether or not the current height and width of the
     * terminal in lines and columns is displayed whilst the widget
     * is being resized.
     */
    void setTerminalSizeHint(bool on) { _terminalSizeHint=on; }
    /**
     * Returns whether or not the current height and width of
     * the terminal in lines and columns is displayed whilst the widget
     * is being resized.
     */
    bool terminalSizeHint() { return _terminalSizeHint; }
    /**
     * Sets whether the terminal size display is shown briefly
     * after the widget is first shown.
     *
     * See setTerminalSizeHint() , isTerminalSizeHint()
     */
    void setTerminalSizeStartup(bool on) { _terminalSizeStartup=on; }

    /**
     * Sets the status of the BiDi rendering inside the terminal display.
     * Defaults to disabled.
     */
    void setBidiEnabled(bool set) { _bidiEnabled=set; }
    /**
     * Returns the status of the BiDi rendering in this widget.
     */
    bool isBidiEnabled() { return _bidiEnabled; }

    /**
     * Sets the terminal screen section which is displayed in this widget.
     * When updateImage() is called, the display fetches the latest character image from the
     * the associated terminal screen window.
     *
     * In terms of the model-view paradigm, the ScreenWindow is the model which is rendered
     * by the TerminalDisplay.
     */
    void setScreenWindow( ScreenWindow* window );
    /** Returns the terminal screen section which is displayed in this widget.  See setScreenWindow() */
    ScreenWindow* screenWindow() const;

    static bool HAVE_TRANSPARENCY;

    void setMotionAfterPasting(MotionAfterPasting action);
    int motionAfterPasting();
    void setConfirmMultilinePaste(bool confirmMultilinePaste);
    void setTrimPastedTrailingNewlines(bool trimPastedTrailingNewlines);

    // maps a point on the widget to the position ( ie. line and column )
    // of the character at that point.
    void getCharacterPosition(const QPointF& widgetPoint,int& line,int& column) const;

    // returns the cell of the image the cursor is drawn in; when the image
    // holds no cursor (hidden, or outside the window) returns cursorPosition(),
    // which may then lie outside the image: check before indexing _image
    Q_INVOKABLE QPoint cursorCell() const;

    void disableBracketedPasteMode(bool disable) { _disabledBracketedPasteMode = disable; }
    bool bracketedPasteModeIsDisabled() const { return _disabledBracketedPasteMode; }

    /// When what this display shows last changed, in ms since the epoch; 0
    /// before it has. The program's output, mostly: its screen window reports
    /// a selection cleared and a scroll the same way. Kept whether the display
    /// is drawn or not, for the app's overview of every pane, which reads it;
    /// Session's activity is reported only while it is monitored.
    Q_INVOKABLE double lastOutputMs() const { return _lastOutputMs; }

    Q_INVOKABLE int hotSpotTypeAt(int x, int y);
    Q_INVOKABLE bool activateHotSpotAt(int x, int y, const QString& action = QString());
    /// Opens a link the user activated: an http or https one through
    /// webLinkActivated when something is connected to it, else with the
    /// system's handler, as a mailto one. Any other does nothing: a file: or an
    /// smb: link in a program's output could start an app.
    void openLink(const QUrl &url);
    Q_INVOKABLE QString hotSpotFilePathAt(int x, int y);
    Q_INVOKABLE QString hotSpotTextAt(int x, int y);
    Q_INVOKABLE void setFilePathWorkDir(const QString& dir);
    Q_INVOKABLE void setFilePathEditorCommand(const QString& cmd);
    Q_INVOKABLE bool resolveAndOpenFileAt(int x, int y);
    Q_INVOKABLE bool openFolder(const QString& path) { return FilePathFilter::openFolder(path); }
    // The existing file or folder under the pointer: { path (absolute), text
    // (as shown, with any :line:col), line, column, isDir }, or an empty map
    Q_INVOKABLE QVariantMap resolveFilePathInfoAt(int x, int y);
    Q_INVOKABLE bool hasSelection() const;
    // The selected text as copyClipboard() copies it, or "" when nothing is selected
    Q_INVOKABLE QString selectedText() const;
    Q_INVOKABLE void copyTextToClipboard(const QString& text);
    Q_INVOKABLE QString extractPathTextAt(int x, int y);
    Q_INVOKABLE int updateHoverHotSpot(int x, int y, bool modifierHeld, bool remoteMode = false);
    Q_INVOKABLE void clearHoverHotSpot();

    int minimumColumns() const { return _minimumColumns; }
    void setMinimumColumns(int columns);
    int panOffset() const { return _panOffset; }
    int panRange() const { return _panRange; }

    /**
     * Takes the sideways part of a scroll event for panning, and returns the
     * angle delta left to scroll with: a null point when it was all taken, or
     * held until the gesture's direction is known. Meant for an item with a
     * panRange; with none it takes nothing.
     *
     * @param phase The event's Qt::ScrollPhase
     * @param scale The pixels of this item in one pixel of @p pixelDelta, so
     *              the text moves with the fingers
     */
    Q_INVOKABLE QPointF panWithWheel(const QPointF& pixelDelta, const QPointF& angleDelta,
                                     int modifiers, int phase, qreal scale);

    /**
     * Tells the display that the person typed @p text, for text that does not
     * come as a key press: pans so that the cursor is in view, and follows the
     * cursor while the program answers.
     */
    Q_INVOKABLE void followTyping(const QString& text = QString());

    int mouseAutohideDelay() const { return _mouseAutohideDelay; }

    /**
    * hide the mouse cursor after @param delay milliseconds of inactivity
    * @param delay < 0 deactivates the behavior
    */
    void autoHideMouseAfter(int delay);

public slots:

    /**
     * Causes the terminal display to fetch the latest character image from the associated
     * terminal screen ( see setScreenWindow() ) and redraw the display.
     */
    void updateImage();

    /** Essentially calls processFilters().
     */
    void updateFilters();

    /**
     * Causes the terminal display to fetch the latest line status flags from the
     * associated terminal screen ( see setScreenWindow() ).
     */
    void updateLineProperties();

    /** Copies the selected text to the clipboard. */
    void copyClipboard();
    /**
     * Pastes the content of the clipboard into the
     * display.
     */
    void pasteClipboard();
    /**
     * Pastes the content of the selection into the
     * display.
     */
    void pasteSelection();

    /**
       * Changes whether the flow control warning box should be shown when the flow control
       * stop key (Ctrl+S) are pressed.
       */
    void setFlowControlWarningEnabled(bool enabled);
    /**
     * Returns true if the flow control warning box is enabled.
     * See outputSuspended() and setFlowControlWarningEnabled()
     */
    bool flowControlWarningEnabled() const
    { return _flowControlWarningEnabled; }

    /**
     * Causes the widget to display or hide a message informing the user that terminal
     * output has been suspended (by using the flow control key combination Ctrl+S)
     *
     * @param suspended True if terminal output has been suspended and the warning message should
     *                     be shown or false to indicate that terminal output has been resumed and that
     *                     the warning message should disappear.
     */
    void outputSuspended(bool suspended);

    /**
     * Sets whether the program whose output is being displayed in the view
     * is interested in mouse events.
     *
     * If this is set to true, mouse signals will be emitted by the view when the user clicks, drags
     * or otherwise moves the mouse inside the view.
     * The user interaction needed to create selections will also change, and the user will be required
     * to hold down the shift key to create a selection or perform other mouse activities inside the
     * view area - since the program running in the terminal is being allowed to handle normal mouse
     * events itself.
     *
     * @param usesMouse Set to true if the program running in the terminal is interested in mouse events
     * or false otherwise.
     */
    void setUsesMouse(bool usesMouse);

    /** See setUsesMouse() */
    bool usesMouse() const;

    void setBracketedPasteMode(bool bracketedPasteMode);
    bool bracketedPasteMode() const;

    void setAlternateScreen(bool alternateScreen);
    bool alternateScreen() const;

    /**
     * Shows a notification that a bell event has occurred in the terminal.
     * TODO: More documentation here
     */
    void bell(const QString& message);

    /**
     * Sets the background of the display to the specified color.
     * @see setColorTable(), setForegroundColor()
     */
    void setBackgroundColor(const QColor& color);

    /**
     * Sets the text of the display to the specified color.
     * @see setColorTable(), setBackgroundColor()
     */
    void setForegroundColor(const QColor& color);

    void selectionChanged();

    // QMLTermWidget
    void setColorScheme(const QString &name);
    QString colorScheme() const;
    QStringList availableColorSchemes();

    // QMLTermWidget: optional override of the default (uncolored) text
    // foreground color, i.e. color-table index DEFAULT_FORE_COLOR.  Used by
    // preserveAnsiColors profiles so the profile "Font color" drives plain
    // text while explicit ANSI/256/truecolor cells keep their real colors.
    // Whether the override is applied is gated by the *Enabled flag (a QML
    // `color` is always valid, so the bool decides apply-vs-clear).  When
    // disabled, the color scheme's foreground (DEFAULT_FORE_COLOR) is restored.
    // The override is re-applied after every setColorScheme() so a scheme
    // reload never clobbers it.
    bool defaultForegroundColorEnabled() const;
    void setDefaultForegroundColorEnabled(bool enabled);
    QColor defaultForegroundColor() const;
    void setDefaultForegroundColor(const QColor &color);
    QColor defaultBackgroundColor() const;
    void setDefaultBackgroundColor(const QColor &color);

    // QMLTermWidget: QML-friendly setter for the keyboard cursor color.
    // When enabled, the given color is forced (setKeyboardCursorColor(false,
    // color)); when disabled, the "use character foreground" behavior is
    // restored (setKeyboardCursorColor(true, QColor())).
    bool keyboardCursorColorEnabled() const;
    void setKeyboardCursorColorEnabled(bool enabled);
    void setKeyboardCursorColorQml(const QColor &color);

    void simulateKeyPress(int key, int modifiers, bool pressed, quint32 nativeScanCode, const QString &text);
    void simulateKeySequence(const QKeySequence &sequence);
    void simulateWheel(int x, int y, int buttons, int modifiers, QPointF angleDelta);
    void simulateMouseMove(int x, int y, int button, int buttons, int modifiers);
    void simulateMousePress(int x, int y, int button, int buttons, int modifiers);
    void simulateMouseRelease(int x, int y, int button, int buttons, int modifiers);
    void simulateMouseDoubleClick(int x, int y, int button, int buttons, int modifiers);

signals:

    /**
     * Emitted for an http or https link the user opened (a click on it, or
     * its menu), in place of opening it with the system's handler, when
     * something is connected.
     */
    void webLinkActivated(const QUrl &url);

    /**
     * Emitted when the user presses a key whilst the terminal widget has focus.
     */
    void keyPressedSignal(QKeyEvent *e, bool fromPaste);

    /**
     * A mouse event occurred.
     * @param button The mouse button (0 for left button, 1 for middle button, 2 for right button, 3 for release)
     * @param column The character column where the event occurred
     * @param line The character row where the event occurred
     * @param eventType The type of event.  0 for a mouse press / release or 1 for mouse motion
     */
    void mouseSignal(int button, int column, int line, int eventType);
    void changedFontMetricSignal(int height, int width);
    void changedContentSizeSignal(int height, int width);

    /**
     * Emitted when the user right clicks on the display, or right-clicks with the Shift
     * key held down if usesMouse() is true.
     *
     * This can be used to display a context menu.
     */
    void configureRequest(const QPoint& position);

    /**
     * When a shortcut which is also a valid terminal key sequence is pressed while
     * the terminal widget  has focus, this signal is emitted to allow the host to decide
     * whether the shortcut should be overridden.
     * When the shortcut is overridden, the key sequence will be sent to the terminal emulation instead
     * and the action associated with the shortcut will not be triggered.
     *
     * @p override is set to false by default and the shortcut will be triggered as normal.
     */
    void overrideShortcutCheck(QKeyEvent* keyEvent,bool& override);

   void isBusySelecting(bool busy);
   void sendStringToEmu(const char*);

   // qtermwidget signals
    void copyAvailable(bool available);
	void termGetFocus();
	void termLostFocus();

    void notifyBell(const QString& bell);
    void usesMouseChanged();

    // QMLTermWidget
    void sessionChanged();
    void sizeChanged();
    void imagePainted();
    void scrollbarValueChanged();
    void scrollbarParamsChanged(int value);
    void vtFontChanged();
    void lineSpacingChanged();
    void availableColorSchemesChanged();
    void colorSchemeChanged();
    void defaultForegroundColorChanged();
    void defaultBackgroundColorChanged();
    void keyboardCursorColorChanged();
    void fullCursorHeightChanged();
    void blinkingCursorStateChanged();
    void boldIntenseChanged();
    void italicEnabledChanged();
    void lowResolutionFontChanged();
    void keyboardCursorShapeChanged();
    void cursorCharacterChanged();
    void sessionSizeActiveChanged();
    void backgroundSizeActiveChanged();
    void onlookerChanged();
    void sessionSizeChanged();
    void promptTagsChanged();
    void plainColorsChanged();
    void minimumColumnsChanged();
    void panChanged();
    /** Emitted when the person pans, not when the view follows the cursor. */
    void pannedByPerson();

protected:
    bool event( QEvent * ) override;

    void resizeEvent(QResizeEvent*);

    virtual void fontChange(const QFont &font);
    void focusInEvent(QFocusEvent* event) override;
    void focusOutEvent(QFocusEvent* event) override;
    // void enterEvent(QEnterEvent* event) override;
    // void leaveEvent(QEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void mouseDoubleClickEvent(QMouseEvent* ev) override;
    void mousePressEvent( QMouseEvent* ) override;
    void mouseReleaseEvent( QMouseEvent* ) override;
    void mouseMoveEvent( QMouseEvent* ) override;
    virtual void extendSelection( const QPoint& pos );
    void wheelEvent( QWheelEvent* ) override;

    bool focusNextPrevChild( bool next );

    // drag and drop
    void dragEnterEvent(QDragEnterEvent* event) override;
    void dropEvent(QDropEvent* event) override;
    void doDrag();
    enum DragState { diNone, diPending, diDragging };

    struct _dragInfo {
      DragState       state;
      QPoint          start;
      QDrag           *dragObject;
    } dragInfo;

    // classifies the 'ch' into one of three categories
    // and returns a character to indicate which category it is in
    //
    //     - A space (returns ' ')
    //     - Part of a word (returns 'a')
    //     - Other characters (returns the input character)
    QChar charClass(const Character &ch) const;

    void clearImage();

    void mouseTripleClickEvent(QMouseEvent* ev);

    // reimplemented
    void inputMethodEvent ( QInputMethodEvent* event ) override;
    QVariant inputMethodQuery( Qt::InputMethodQuery query ) const override;

    // QMLTermWidget
    void paint(QPainter * painter) override;
    virtual void geometryChange(const QRectF & newGeometry, const QRectF & oldGeometry) override;
    void inputMethodQuery(QInputMethodQueryEvent *event);
    void itemChange(ItemChange change, const ItemChangeData & value) override;

    // GPU text-rendering (Phase 2: PER-PROFILE renderer + live node-family swap).
    //
    // Branches the scene-graph node build between the legacy software path and the
    // opt-in GPU (scene-graph) path. The base class QQuickPaintedItem overrides
    // updatePaintNode() to build/update a QSGPainterNode and does
    //     QSGPainterNode *node = static_cast<QSGPainterNode *>(oldNode);
    // with NO type check (also `delete oldNode;` when width()<=0||height()<=0).
    // Verified against the actual .cpp body, not just private headers:
    // qtdeclarative v6.10.1, src/quick/items/qquickpainteditem.cpp — the cast is on
    // the oldNode PARAMETER (not d->node) and is reached only when width>0&&height>0
    // (the <=0 branch deletes oldNode and returns nullptr first). Our installed Qt
    // is 6.10.1. We must therefore never hand the framework a node of a different
    // family than it expects: never pass our GPU QSGNode tree to the base, and
    // never pass the base's QSGPainterNode into our GPU builder.
    //
    // RENDERER IS NOW PER-INSTANCE AND DYNAMIC. The master gpuTextEnabled() flag is
    // read once per process, but when it is ON the actual renderer is chosen PER
    // PANE by _useGpuTextNow() (= master AND !_lowResolutionFont). A crisp profile
    // uses the GPU path; a retro (¼-res-captured) profile uses legacy. _lowResolution
    // Font is bound from QML to the profile's FontManager.lowResolutionFont, so a
    // LIVE profile switch on a tab flips the renderer. updatePaintNode() detects a
    // family change (current _useGpuTextNow() != _gpuModeActive, the family that
    // built oldNode) and performs the swap SAFELY:
    //   GPU->legacy : delete our GPU root (frees the whole OwnedByParent subtree),
    //                 null our typed handles + clear the pooled-line vector, then
    //                 `return QQuickPaintedItem::updatePaintNode(nullptr, data)` so
    //                 the base builds a FRESH QSGPainterNode (it never sees our node).
    //   legacy->GPU : oldNode is the base's QSGPainterNode — delete it, then build
    //                 our GPU tree from a NULL root (we never hand it to the base).
    // Either direction starts the new family from scratch, so oldNode's family on
    // every subsequent frame matches _gpuModeActive — the invariant the unchecked
    // base cast relies on.
    //
    // TODO(UAF): on legacy->GPU we delete the base's painter node, which leaves
    // QQuickPaintedItem's private d->node DANGLING (it is private; we cannot null
    // it). SAFE for the current Qt (6.10.1) — the base reads d->node only via the
    // oldNode parameter we control and overwrites it before reading when it next
    // builds; releaseResources() merely nulls it; our geometryChange() override does
    // not invoke the base's node teardown. The residual risk on a future Qt: any
    // base path that derefs d->node WITHOUT going through our oldNode would touch
    // freed memory. Re-audit qquickpainteditem.cpp on every Qt bump (see the
    // matching TODO in updatePaintNode()). The QQuickPaintedItem painter-node texture provider is also
    // off the active capture path here: kterminal is a ShaderEffectSource sourceItem
    // (layer.enabled), so QQuickItem's LAYER texture provider captures whatever node
    // subtree we return — which is exactly why the GPU custom-node tree renders
    // through the shader pipeline at all.
    //
    // Master flag OFF (default): delegate every frame to QQuickPaintedItem::update
    //   PaintNode() so the existing QImage->texture software renderer is byte-for-byte
    //   unchanged. ON + retro pane: same legacy delegation. ON + crisp pane: build
    //   our own QSGNode tree and never call the base implementation.
    QSGNode *updatePaintNode(QSGNode *oldNode, UpdatePaintNodeData *data) override;

    // GPU text-rendering (Phase 2a). Rebuilds the scene-graph content under
    // 'root' from the current _image, using walkVisibleRuns() for run assembly
    // (shared with the legacy drawContents()). Per visible line it builds:
    //   - background quads (window bg + per-run solid bg) via createRectangleNode()
    //   - a QSGTextNode (createTextNode()) holding the line's glyph runs, each a
    //     QTextLayout with the run's font (bold/italic) + char format
    //     (underline/strikeout) at the run's logical pixel position.
    // Runs in LOGICAL coordinates; the scene graph rasterizes glyphs at the
    // render context's device pixel ratio (parity with the legacy QImage path).
    // Render-thread only (called from updatePaintNode()).
    void buildGpuNodes(QSGNode *root);

protected slots:

    void scrollBarPositionChanged(int value);
    // Coalesced repaint for a burst of scroll ticks (see _scrollRepaintTimer).
    void scrollRepaintTimeout();
    void blinkEvent();
    void blinkCursorEvent();

    //Renables bell noises and visuals.  Used to disable further bells for a short period of time
    //after emitting the first in a sequence of bell events.
    void enableBell();

private slots:

    void swapColorTable();
    void tripleClickTimeout();  // resets possibleTripleClick

private:
    void emitCurrentSizeIfActive();
    void scheduleVisibleRepaint();

    // The text of a row from its first character that is no space
    QString rowText(int line, int &startCol) const;
    // A web link that takes several rows, or one the program marked (OSC 8)
    struct BrokenLink {
        QString url;                    // the whole link; empty for none
        int firstLine = 0;              // the first of its rows on the screen
        QVector<QPair<int, int>> spans; // the columns [start, end) it covers on each, from firstLine on
        QMap<int, QVector<QPair<int, int>>> runs; // by row, of one the program marked: it may take several parts of it
    };
    BrokenLink linkAt(int x, int y) const;
    BrokenLink markedLinkAt(int x, int y) const;
    BrokenLink brokenLinkAt(int charLine, int charColumn) const;
    QVector<QPair<int, int>> markedRuns(int line, quint16 number) const;
    QString markedText(int line, quint16 number) const;
    bool activateBrokenUrl(QString url, const QString& action);

    // -- Drawing helpers --

    // determine the width of this text
    int textWidth(int startColumn, int length, int line) const;
    // determine the area that encloses this series of characters
    QRect calculateTextArea(int topLeftX, int topLeftY, int startColumn, int line, int length);

    // divides the part of the display specified by 'rect' into
    // fragments according to their colors and styles and calls
    // drawTextFragment() to draw the fragments
    void drawContents(QPainter &paint, const QRect &rect);

    // --- Shared cell-walk / run-assembly (legacy + GPU) ---
    //
    // One per-style run produced by walkVisibleRuns(). A run is a maximal
    // horizontal span of cells on a single line that share foreground color,
    // background color and rendition (the exact break conditions from the
    // legacy drawContents() loop), expanded into 'text' (with extended/combining
    // chars resolved). All other run-derived flags the renderers need are
    // carried here so the cell-walk lives in exactly one place and the legacy
    // (QPainter) and GPU (scene-graph) consumers differ only in how they draw a
    // run — never in how runs are formed. Coordinates are in LOGICAL pixels
    // (same units as _fontWidth/_fontHeight); device-pixel scaling is applied by
    // the scene graph / painter target, not here (see updatePaintNode()).
    struct TextRun {
        int column;                 // starting grid column (x)
        int line;                   // grid line (y)
        int length;                 // number of cells the run spans (incl. wide-char trailing cells)
        std::wstring text;          // resolved code points for the run
        const Character* style;     // &_image[loc(column,line)] — fg/bg/rendition source
        bool tooWide;               // legacy "tooWide": advance >= 2*_fontWidth (clamp-draw)
        bool lineDraw;              // run is VT100 line/box-drawing (affects fixedFont/area calc)
        LineProperty lineProperty;  // _lineProperties[line] (DECDWL/DECDHL bits) — 2b transform hook
    };

    // Walks the cell grid covered by 'rect' exactly as drawContents() does
    // (same clamping, same run-break predicate, same wide-char / extended-char
    // handling, same double-height line skip) and invokes 'emitRun' once per run.
    // The text-area geometry for a run is computed by runTextArea() so both
    // renderers position identically. This is the single source of truth for
    // run assembly; drawContents() and the GPU builder are thin consumers.
    // (The callback is NOT named 'emit' — that is Qt's empty signal macro and
    // would make the call site expand to a no-op unused-value expression.)
    void walkVisibleRuns(const QRect& rect,
                         const std::function<void(const TextRun&)>& emitRun) const;

    // Logical-pixel rectangle a run occupies, mirroring calculateTextArea() with
    // the line-draw fixedFont override folded in (line-draw runs are measured as
    // non-fixed-font, exactly as the legacy loop did via its temporary _fixedFont
    // = false). Does NOT apply the DECDWL/DECDHL world transform — that stays in
    // each consumer (legacy: QPainter world transform; GPU 2b: QSGTransformNode).
    QRect runTextArea(const TextRun& run) const;
    // draws a section of text, all the text in this section
    // has a common color and style
    void drawTextFragment(QPainter& painter, const QRect& rect,
                          const std::wstring& text, const Character* style, bool tooWide);
    // draws the background for a text fragment
    // if useOpacitySetting is true then the color's alpha value will be set to
    // the display's transparency (set with setOpacity()), otherwise the background
    // will be drawn fully opaque
    void drawBackground(QPainter& painter, const QRect& rect, const QColor& color,
                        bool useOpacitySetting);
    // draws the cursor character
    void drawCursor(QPainter& painter, const QRect& rect , const QColor& foregroundColor,
                                       const QColor& backgroundColor , bool& invertColors);
    // draws the characters or line graphics in a text fragment
    void drawCharacters(QPainter& painter, const QRect& rect,  const std::wstring& text,
                                           const Character* style, bool invertCharacterColor,
                                           bool tooWide = false);
    // draws a string of line graphics
    void drawLineCharString(QPainter& painter, int x, int y,
                            const std::wstring& str, const Character* attributes) const;

    // draws the preedit string for input methods
    void drawInputMethodPreeditString(QPainter& painter , const QRect& rect);

    // --

    // maps an area in the character image to an area on the widget
    QRect imageToWidget(const QRect& imageArea) const;

    // the area where the preedit string for input methods will be draw
    QRect preeditRect() const;

    // shows a notification window in the middle of the widget indicating the terminal's
    // current size in columns and lines
    void showResizeNotification();

    // scrolls the image by a number of lines.
    // 'lines' may be positive ( to scroll the image down )
    // or negative ( to scroll the image up )
    // 'region' is the part of the image to scroll - currently only
    // the top, bottom and height of 'region' are taken into account,
    // the left and right are ignored.
    void scrollImage(int lines , const QRect& region);

    // shows the multiline prompt
    bool multilineConfirmation(const QString& text);

    void calcGeometry();
    void propagateSize();
    void updateImageSize();
    void makeImage();
    void calDrawTextAdditionHeight(QPainter& painter);

    void paintFilters(QPainter& painter);

    // returns a region covering all of the areas of the widget which contain
    // a hotspot
    QRegion hotSpotRegion() const;

    // returns the position of the cursor in columns and lines
    QPoint cursorPosition() const;

    // redraws the cursor
    void updateCursor();

    bool handleShortcutOverrideEvent(QKeyEvent* event);

    bool isLineChar(Character c) const;
    bool isLineCharString(const std::wstring& string) const;

    void hideStaleMouse() const; // conditionally hides the mouse cursor

    // the window onto the terminal screen which this display
    // is currently showing.
    QPointer<ScreenWindow> _screenWindow;

    bool _allowBell;

    QGridLayout* _gridLayout;

    bool _fixedFont; // has fixed pitch
    bool _fixedFont_original; // used only in textWidth()
    int  _fontHeight;     // height
    int  _fontWidth;     // width
    int  _fontAscent;     // ascend
    int  _drawTextAdditionHeight;   // additional height to prevent font truncation
    bool _drawTextTestFlag;         // indicates when text drawing metrics are being tested
    bool _boldIntense;   // Whether intense colors should be rendered with bold font
    bool _italicEnabled; // Whether italic rendition is allowed
    // PER-INSTANCE retro flag (bound from QML to FontManager.lowResolutionFont).
    // Selects the renderer family for this pane: GPU text iff !_lowResolutionFont
    // (and gpuTextEnabled()). May change at runtime on a live profile switch; the
    // setter calls update() to force the node-family swap in updatePaintNode().
    bool _lowResolutionFont = false;
    bool _useFBORendering; // Whether to use FramebufferObject (true) or Image (false)

    int _leftMargin;    // offset
    int _topMargin;    // offset

    int _lines;      // the number of lines that can be displayed in the widget
    int _columns;    // the number of columns that can be displayed in the widget

    int _usedLines;  // the number of lines that are actually being used, this will be less
                    // than 'lines' if the character image provided with setImage() is smaller
                    // than the maximum image size which can be displayed

    int _usedColumns; // the number of columns that are actually being used, this will be less
                     // than 'columns' if the character image provided with setImage() is smaller
                     // than the maximum image size which can be displayed

    int _contentHeight;
    int _contentWidth;

    // Sideways panning of an item too narrow for _minimumColumns. _leftMargin
    // has _panOffset taken off it, so whatever turns a cell into a position or
    // back through _leftMargin follows the pan. All 0 when the columns fit.
    int _minimumColumns = 0;
    int _panRange = 0;          // how many pixels of the columns do not fit
    int _panOffset = 0;         // how many of them are out of view on the left
    qreal _panPosition = 0;     // _panOffset before rounding, so slow pans add up
    int _panFontWidth = 0;      // the cell width _panPosition was measured with

    int panStep() const;
    void updatePanRange(bool narrow);
    bool setPanPosition(qreal position);
    void panByPerson(qreal pixels);
    bool panToColumns(int first, int last);

    // The scroll gesture under way: its direction is decided from its first
    // pixels and kept to its end, so that a swipe up or down never drifts
    // sideways, nor a sideways one scrolls.
    enum class WheelAxis { Undecided, Vertical, Horizontal };
    WheelAxis _wheelAxis = WheelAxis::Undecided;
    QPointF _wheelTravel;       // pixels so far, while undecided
    QPointF _wheelHeldAngle;    // the angle delta held back meanwhile

    // Typing brings the cursor into view and follows it for a moment, as what
    // was typed comes back from the program. Output that runs past the typed
    // text is not followed as it comes: the cursor is looked for once more
    // when it pauses, at the next prompt if the command is done by then. Ended
    // by the person panning or pressing a mouse button.
    static const int FOLLOW_TYPING_TIME = 1000;
    static const int FOLLOW_PAUSE_TIME = 100;
    bool _followTyping = false;
    QElapsedTimer _followClock;
    qint64 _followLastLine = 0; // the last line the typed text can reach
    QTimer* _followPauseTimer = nullptr;
    qint64 cursorLine() const;
    int typingColumn() const;
    void panToTyping();
    void followTypingOutput();
    void stopFollowingTyping();

    // Pans while a selection is dragged past a side of the item.
    static const int SELECTION_PAN_INTERVAL = 40;
    QTimer* _selectionPanTimer = nullptr;
    QPoint _selectionPanPos;
    void updateSelectionPan(const QPoint& pos);
    void selectionPanEvent();

    int _lastEmittedHeight = 0;  // Track last emitted size to suppress
    int _lastEmittedWidth = 0;   // redundant SIGWINCH on tab switch
    bool _sessionSizeActive = true;
    // Hidden, in a tab that is not shown, and given the size the shown tab
    // has: it sets the session's size as if it were shown, so a program
    // started in a background tab sees the size it will be shown at.
    bool _backgroundSizeActive = false;
    bool _onlooker = false;
    bool _visibleRepaintPending = false;
    bool _screenWindowResizeFrozen = false;
    Character* _image; // [lines][columns]
               // only the area [usedLines][usedColumns] in the image contains valid data

    int _imageSize;
    QVector<LineProperty> _lineProperties;

    ColorEntry _colorTable[TABLE_COLORS];
    uint _randomSeed;

    bool _resizing;
    bool _terminalSizeHint;
    bool _terminalSizeStartup;
    bool _bidiEnabled;
    bool _mouseMarks;
    bool _bracketedPasteMode;
    bool _disabledBracketedPasteMode;

    // Last cell (column,line) reported to the program via a buttonless motion
    // event (xterm mode 1003 / 1002 drag). Mouse-move events arrive at the
    // pointer device's full sample rate (hundreds/sec, sub-cell deltas); the
    // terminal protocol only conveys cell granularity, so emitting a motion
    // report for every pixel-level move floods the PTY with identical
    // sequences. We coalesce by suppressing motion reports whose cell is
    // unchanged from the previous one. (-1,-1) means "no motion reported yet".
    QPoint _lastMouseMoveCell = QPoint(-1, -1);

    bool _alternateScreen = false;

    // Keyboard text selection (Shift+Arrow, normal screen only).
    // _kbSelLeftLimit: leftmost selectable column on the anchor line,
    // detected by scanning for prompt-ending chars ($, %, #, >, ]).
    bool    _kbSelActive = false;
    QPoint  _kbSelAnchor;
    QPoint  _kbSelEnd;
    int     _kbSelLeftLimit = 0;

    QPoint  _iPntSel; // initial selection point
    QPoint  _pntSel; // current selection point
    QPoint  _tripleSelBegin; // help avoid flicker
    int     _actSel; // selection state
    bool    _wordSelectionMode;
    bool    _lineSelectionMode;
    bool    _preserveLineBreaks;
    bool    _columnSelectionMode;

    QClipboard*  _clipboard;
    ScrollBar* _scrollBar;
    QTermWidget::ScrollBarPosition _scrollbarLocation;
    QString     _wordCharacters;
    int         _bellMode;

    bool _blinking;   // hide text in paintEvent
    bool _hasBlinker; // has characters to blink
    bool _cursorBlinking;     // hide cursor in paintEvent
    bool _hasBlinkingCursor;  // has blinking cursor enabled
    bool _allowBlinkingText;  // allow text to blink
    bool _ctrlDrag;           // require Ctrl key for drag
    TripleClickMode _tripleClickMode;
    bool _isFixedSize; //Columns / lines are locked.
    QTimer* _blinkTimer;  // active when hasBlinker
    QTimer* _blinkCursorTimer;  // active when hasBlinkingCursor
    static std::shared_ptr<QTimer> _hideMouseTimer;
    // Coalesces the (expensive) filter pass behind output bursts. updateImage()
    // restarts this single-shot timer on every flush so a burst of N flushes
    // collapses to ONE processFilters() once output settles. Parented to this,
    // so it never fires after destruction. flushPendingFilters() forces it to
    // run early whenever a consumer needs fresh hotspots.
    QTimer* _filterUpdateTimer;

    // Where the prompts a paired device typed to Claude Code are drawn. Found
    // again at the end of every updateImage(), with what the history held kept
    // between finds, so a tag moves with its prompt in the same frame. Nothing
    // is read while the session's prompts include no device's.
    PromptTagFinder _promptTagFinder;
    QVariantList _promptTags;   // see promptTags()
    void takePromptSources();
    void updatePromptTags();

    // Coalesces rapid SCROLL ticks. scrollBarPositionChanged() always lands the
    // model at the final position (scrollTo); during a trackpad/wheel fling many
    // valueChanged() ticks fire per displayed frame, so instead of running a full
    // updateImage() (diff + reshape) per tick, we restart this 0ms single-shot
    // timer and run ONE updateImage() once the burst settles. Parented to this,
    // so it never fires after destruction. Output/keystroke-driven updateImage()
    // stays immediate; only scroll ticks route through here.
    QTimer* _scrollRepaintTimer;
    bool _scrollRepaintPending = false;

    //QMenu* _drop;
    QString _dropText;
    int _dndFileCount;

    bool _possibleTripleClick;  // is set in mouseDoubleClickEvent and deleted
                               // after QApplication::doubleClickInterval() delay


    QLabel* _resizeWidget;
    QTimer* _resizeTimer;

    bool _flowControlWarningEnabled;

    //widgets related to the warning message that appears when the user presses Ctrl+S to suspend
    //terminal output - informing them what has happened and how to resume output
    QLabel* _outputSuspendedLabel;

    uint _lineSpacing;
    QString _colorScheme;
    bool _colorsInverted; // true during visual bell

    QSize _size;

    qreal _opacity;

    QPixmap _backgroundImage;
    BackgroundMode _backgroundMode;

    // list of filters currently applied to the display.  used for links and
    // search highlight
    TerminalImageFilterChain* _filterChain;
    FilePathFilter* _filePathFilter = nullptr;
    QRegion _mouseOverHotspotArea;
    bool _modifierHighlight = false;
    bool _hoverFromSmartResolve = false;
    int _hoverStartLine = 0, _hoverStartCol = 0, _hoverEndLine = 0, _hoverEndCol = 0;
    // The columns [first, second) underlined on each line from _hoverStartLine,
    // for a path a program broke over rows by itself (empty otherwise): only
    // its text, not the indent before it or the blank row end after it.
    QVector<QPair<int, int>> _hoverLineSpans;
    void hoverColumnsOnLine(int line, int &startCol, int &endCol) const;
    // The same by line for a link the program marked, which may take several parts of one
    QMap<int, QVector<QPair<int, int>>> _hoverLineRuns;
    QVector<QPair<int, int>> hoverRunsOnLine(int line) const;
    FilePathFilter::RowEndCache _rowEndCache;
    bool findFilePathAt(int x, int y, bool acrossWords, FilePathFilter::LinePath &match,
                        int &startLine, int &startCol, int &endLine, int &endCol,
                        QVector<QPair<int, int>> *lineSpans = nullptr);
    QString extractPathTextBoundsAt(int x, int y, int &startLine, int &startCol, int &endLine, int &endCol);

    // Apply/clear the default-foreground and keyboard-cursor color overrides
    // based on their value + enabled flags (see the Q_PROPERTYs above).
    void applyDefaultColorOverrides();
    void applyKeyboardCursorColor();

    QTermWidget::KeyboardCursorShape _cursorShape;
    QString _cursorCharacter;

    // custom cursor color.  if this is invalid then the foreground
    // color of the character under the cursor is used
    QColor _cursorColor;

    // optional override of the default (uncolored) text foreground color.
    // _defaultForegroundColor holds the desired color; _defaultForegroundEnabled
    // gates whether it is applied to color-table index DEFAULT_FORE_COLOR.
    // re-applied after every setColorScheme() so scheme reloads don't clobber it.
    QColor _defaultForegroundColor;
    bool _defaultForegroundEnabled = false;
    // the same for the default background, index DEFAULT_BACK_COLOR, applied
    // with the foreground's: while _defaultForegroundEnabled, if valid.
    QColor _defaultBackgroundColor;

    // desired keyboard cursor color + enable flag.  _keyboardCursorColorEnabled
    // gates whether _keyboardCursorColorValue is forced via setKeyboardCursorColor().
    QColor _keyboardCursorColorValue;
    bool _keyboardCursorColorEnabled = false;


    MotionAfterPasting mMotionAfterPasting;
    bool _confirmMultilinePaste;
    bool _trimPastedTrailingNewlines;

    struct InputMethodData
    {
        std::wstring preeditString;
        QRect previousPreeditRect;
    };
    InputMethodData _inputMethodData;

    static bool _antialiasText;   // do we antialias or not

    //the delay in milliseconds between redrawing blinking text
    static const int TEXT_BLINK_DELAY = 500;

    int _leftBaseMargin;
    int _topBaseMargin;

    // QMLTermWidget port functions
    QFont m_font;
    QPalette m_palette;
    QPalette::ColorRole m_color_role;
    KSession *m_session;
    bool m_full_cursor_height;

    QFont font() const { return m_font; }

    // Per-codepoint horizontal-advance cache. m_font is invariant for an entire
    // frame, so QFontMetrics(font()).horizontalAdvance(QChar(c)) for a given
    // codepoint never changes between font mutations. The hot updateImage() /
    // drawContents() run-break loops query it per cell; caching turns each query
    // into an array index (ASCII) or a hash lookup, replacing a CoreText/HarfBuzz
    // font-engine call. For a monospace terminal font the advance does not depend
    // on rendition (bold/italic) — the run-break logic already splits runs on
    // rendition change and _fixedFont is gated on equal REPCHAR advances — so
    // keying purely on the codepoint reproduces today's values exactly.
    // Invalidated by clearAdvanceCache() whenever m_font changes (fontChange()).
    int charAdvance(uint c) const
    {
        if (c < 128) {
            int a = _asciiAdvance[c];
            if (a < 0) {
                a = QFontMetrics(m_font).horizontalAdvance(QChar(c));
                _asciiAdvance[c] = a;
            }
            return a;
        }
        auto it = _advanceCache.constFind(c);
        if (it != _advanceCache.constEnd())
            return it.value();
        const int a = QFontMetrics(m_font).horizontalAdvance(QChar(c));
        _advanceCache.insert(c, a);
        return a;
    }
    void clearAdvanceCache()
    {
        _asciiAdvance.fill(-1);
        _advanceCache.clear();
    }
    // -1 sentinel == "not yet computed". Mutable: charAdvance() is a logically
    // const lazy memoization called from const-ish hot paths.
    mutable std::array<int, 128> _asciiAdvance { };  // value-init -> all 0, reset to -1 in ctor/clear
    mutable QHash<uint, int> _advanceCache;

    // Slack (in logical px) for the run-break "is this glyph the cell width?"
    // tests. _fontWidth is an INTEGER cell width derived from REPCHAR; on macOS
    // fontChange() bumps it up by 1px of headroom (PreferFullHinting leaves
    // fractional advances) — see fontChange(). But charAdvance() returns the
    // INTEGER-truncated per-glyph advance from QFontMetrics, so for a normal
    // monospace glyph charAdvance(c) == _fontWidth - 1 after that bump. A strict
    // `charAdvance(c) < _fontWidth` then reads EVERY ordinary cell as "smallWidth"
    // and forces a per-cell run break (runs == cell count → no consolidation),
    // which is purely a rounding artifact, not a real sub-cell glyph. We tolerate
    // exactly that headroom so ordinary cells merge into one run while genuinely
    // narrow/wide glyphs (half/full-width forms, etc., which differ by ≥2px) still
    // break. Set in fontChange() to the headroom actually applied (0 or 1).
    int _cellAdvanceSlack = 0;
    // Per-glyph absolute letter spacing (logical px) the GPU text path applies to
    // its run font so each glyph advances EXACTLY _fontWidth — i.e. it forces the
    // monospace grid. QTextLayout lays glyphs out at their NATURAL fractional
    // advance (~_fontWidth-0.6 on macOS); without this correction the glyphs creep
    // left within a run and accumulate a multi-cell drift by the right edge (the
    // legacy QPainter path does not drift). Set in fontChange() to
    // (_fontWidth - representativeNaturalAdvance) so naturalAdvance + spacing ==
    // _fontWidth per cell. Applied via QFont::AbsoluteSpacing (ADDITIVE — see Qt
    // docs) on the run font in buildGpuNodes(). 0 when the font happens to be
    // exactly cell-width. GUI-thread-written in fontChange(), render-thread-read in
    // buildGpuNodes()/getGpuLayout(); the write side calls update() and the sync
    // window blocks the GUI thread, so no torn read.
    qreal _gpuLetterSpacing = 0.0;
    // True iff 'adv' is meaningfully narrower than the cell (real sub-width glyph,
    // not the integer-rounding headroom). Used only by run-break predicates.
    bool advanceIsNarrow(int adv) const { return adv < _fontWidth - _cellAdvanceSlack; }
    // True iff 'adv' is meaningfully wider than the cell. Used only by run-break
    // predicates; the separate `tooWide` clamp keys on >= 2*_fontWidth and is
    // intentionally NOT slack-adjusted.
    bool advanceIsWide(int adv) const { return adv > _fontWidth + _cellAdvanceSlack; }

    const QPalette palette() { return m_palette; }
    void setPalette(const QPalette &p){ m_palette = p; }

    QPalette::ColorRole backgroundRole() { return m_color_role; }
    void setBackgroundRole(QPalette::ColorRole role) { m_color_role = role; }

    void update(const QRegion &region);
    void update();

    QRect contentsRect() const;
    QSize size() const;

    void setSession(KSession *session);
    KSession* getSession();

    QVariantList promptTags() const { return _promptTags; }
    QColor plainForegroundColor() const { return _colorTable[DEFAULT_FORE_COLOR].color; }
    QColor plainBackgroundColor() const { return _colorTable[DEFAULT_BACK_COLOR].color; }

    QSize getTerminalSize();
    bool sessionSizeActive() const { return _sessionSizeActive; }
    void setSessionSizeActive(bool active);

    bool getUsesMouse();

    int getScrollbarValue();
    int getScrollbarMaximum();
    int getScrollbarMinimum();

    QSize getFontMetrics();

    void setFullCursorHeight(bool val);

    bool _drawLineChars;

    int _mouseAutohideDelay;

    // --- GPU text-rendering scaffold (Phase 1) ---

    // Process-wide MASTER opt-in for the GPU scene-graph renderer. Read ONCE (the
    // first time any TerminalDisplay is constructed) from a deterministic marker
    // file and cached for the lifetime of the process. Default (no file) = legacy
    // software path for EVERY pane. When ON, the renderer is decided PER PANE by
    // _useGpuTextNow() (master gate AND not low-res), so crisp profiles use the GPU
    // path and retro (¼-res) profiles use legacy — and a pane may switch families
    // at runtime on a live profile change. See updatePaintNode(). See the .cpp for
    // the exact path and the touch/rm toggle.
    static bool gpuTextEnabled();

    // PER-INSTANCE renderer decision for THIS pane, evaluated every frame in
    // updatePaintNode(): true iff the master flag is on AND this pane is NOT
    // low-resolution (retro). Equivalently: GPU distance-field text is used iff the
    // ShaderEffectSource captures this pane at full resolution. NOT cached/static —
    // it tracks _lowResolutionFont, which the profile can flip on a live tab.
    bool _useGpuTextNow() const { return gpuTextEnabled() && !_lowResolutionFont; }

    // The renderer family that produced the node currently held by the scene graph
    // for this item (i.e. what oldNode IS on the next updatePaintNode() call):
    // true  = our GPU QSGNode tree (_gpuRootNode),
    // false = the base QQuickPaintedItem's QSGPainterNode.
    // updatePaintNode() compares _useGpuTextNow() against this to detect a family
    // change and perform the SAFE swap (never handing the base our node, nor a
    // QSGPainterNode to our GPU builder — the base static_casts oldNode to
    // QSGPainterNode* unchecked). Initialized to the master-flag-OFF family
    // (false/legacy); the first frame sets it to whatever family it actually built.
    // Render-thread-only (touched solely inside updatePaintNode()).
    bool _gpuModeActive = false;

    // Root of the GPU path's scene-graph subtree. Owned by the scene graph and
    // touched ONLY inside updatePaintNode() on the render thread. nullptr until
    // the first GPU-path frame. Unused on the legacy path.
    QSGNode *_gpuRootNode = nullptr;

    // Explicit, typed handle to the Phase-1 background-fill rect, so the GPU path
    // never relies on root->firstChild() identity to recover it. firstChild()
    // would silently mis-cast if Phase 2 ever PREPENDS a child (e.g. a background
    // image/quad ahead of the fill) — an unchecked downcast to QSGRectangleNode*
    // on a foreign node type is UB. Keeping the pointer makes the bg node's
    // identity an explicit invariant instead of a positional assumption.
    // Owned by the scene graph (child of _gpuRootNode, OwnedByParent); this is a
    // non-owning cache, valid only on the render thread inside updatePaintNode().
    // Set back to nullptr whenever _gpuRootNode is (re)created so it can never
    // dangle across a root rebuild. Unused on the legacy path.
    QSGRectangleNode *_gpuBackgroundNode = nullptr;

    // Holds the line containers while _panRange is not 0, for their text to end
    // at the item's sides; nullptr otherwise, the containers then being children
    // of _gpuRootNode itself. Owned and valid as _gpuBackgroundNode is.
    QSGClipNode *_gpuClipNode = nullptr;
    QSGNode *updateGpuClip(QSGNode *root);

    // --- GPU text-rendering (Phase 2a/2b): per-line content subtree ---
    //
    // One per-visible-line container appended under _gpuRootNode AFTER
    // _gpuBackgroundNode (so the window-bg fill always paints first / behind).
    // Each container holds that line's background quads and its QSGTextNode glyph
    // runs. Typed handles (NOT root->childAtIndex/firstChild) so the tree is
    // recovered explicitly, matching the bg-node invariant.
    //
    // NODE REUSE / CLEARING CONTRACT (the fix for the per-frame ghosting+leak):
    //   QSGNode::removeAllChildNodes() only DETACHES children (markDirty
    //   DirtyNodeRemoved + parent=nullptr) — it does NOT delete them, even when
    //   OwnedByParent (verified against qtdeclarative v6.10.1
    //   qsgnode.cpp::removeAllChildNodes/destroy). The old Phase-2a builder called
    //   removeAllChildNodes() and rebuilt fresh nodes each frame, which (a) LEAKED
    //   every per-run text+bg node every frame and (b) relied on detach-drops-it
    //   batch behavior for correctness. We instead keep explicit POOLS of the
    //   QSGTextNode / QSGRectangleNode children per line and REUSE them in place:
    //   each frame we update only the slots we need (geometry/color/layout),
    //   hide+detach the unused tail WITHOUT leaking (we own the pointers and
    //   either reuse or delete them), and never orphan a node. This both removes
    //   the leak and makes "only the current frame's content is in the tree" an
    //   explicit invariant rather than an emergent one.
    struct GpuLine {
        QSGNode*                       container = nullptr; // child of root or _gpuClipNode, OwnedByParent
        std::vector<QSGRectangleNode*> bgPool;   // reusable per-run bg quads
        std::vector<QSGTextNode*>      textPool; // reusable per-run glyph nodes
        int usedBg   = 0;  // # of bgPool entries currently attached (live this frame)
        int usedText = 0;  // # of textPool entries currently attached (live this frame)
    };
    std::vector<GpuLine> _gpuLineNodes;

    // --- Shaped-layout LRU cache (Phase 2b perf) ---
    //
    // A SCROLL shifts identical run content (same code points, font, colors,
    // rendition) to new grid positions: only the node ORIGIN changes, never the
    // shaped glyph run. QTextLayout shaping (CoreText/HarfBuzz) is the dominant
    // per-frame sub-cost, so we cache the shaped
    // QTextLayout keyed by everything that affects shaping/appearance and reuse it
    // across frames, re-positioning only. Bounded LRU (FIFO eviction by access
    // order) so memory stays flat under churn. Render-thread-only (built/used
    // inside buildGpuNodes()); invalidated wholesale on font change.
    // Key = (code points, rendition). NOT foreground color: we set no
    // QTextLayout format ranges, so color is applied on the QSGTextNode via
    // setColor() and does NOT affect the shaped layout. Keying on color alone
    // would needlessly split the cache for syntax-highlighted output (same word,
    // many colors → one shaped layout suffices). The run font's style flags are
    // fully derived from `rendition`, and a font-generation change resets the
    // whole cache (fontKey), so (text, rendition) uniquely identifies the shape.
    struct GpuLayoutKey {
        std::wstring text;
        quint16      rendition;   // bold/italic/underline/strikeout/overline/etc.
        bool operator==(const GpuLayoutKey& o) const
        { return rendition == o.rendition && text == o.text; }
    };
    struct GpuLayoutKeyHash {
        std::size_t operator()(const GpuLayoutKey& k) const noexcept
        {
            std::size_t h = std::hash<std::wstring>()(k.text);
            h ^= std::hash<quint32>()(k.rendition) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
            return h;
        }
    };
    // Each cache entry owns a heap QTextLayout (kept alive because QSGTextNode's
    // addTextLayout() reads the layout at build time; the node copies the glyph
    // runs into its own geometry, so the layout can be reused for the NEXT node
    // immediately after — but we keep it cached for future frames). The order list
    // gives O(1) LRU eviction.
    struct GpuLayoutEntry {
        std::unique_ptr<QTextLayout> layout;
        qreal ascent = 0;   // cached tl.ascent() so positioning needs no re-query
        qreal width  = 0;   // cached line natural width (diagnostics / future clamp)
        std::list<GpuLayoutKey>::iterator lruIt; // position in _gpuLayoutLru (O(1) promote)
    };
    std::unordered_map<GpuLayoutKey, GpuLayoutEntry, GpuLayoutKeyHash> _gpuLayoutCache;
    std::list<GpuLayoutKey> _gpuLayoutLru;            // front = most-recently used
    static constexpr int GPU_LAYOUT_CACHE_MAX = 2048; // bounded; ~cols*lines worst case
    // The display font that the cached layouts were shaped with. m_font mutates on
    // profile/font change; any mismatch invalidates the whole cache (a font swap
    // re-shapes everything anyway). Compared by key string so we don't depend on
    // QFont operator== subtleties across rebuilds.
    QString _gpuLayoutCacheFontKey;
    // Look up (or shape+insert) the cached layout for a run. Returns a borrowed
    // pointer valid until the next eviction; the caller must use it before the
    // next getGpuLayout() that could evict. Render-thread-only.
    QTextLayout* getGpuLayout(const std::wstring& text, const QFont& font,
                              quint16 rendition, const QString& fontKey,
                              qreal& outAscent);
    void clearGpuLayoutCache();

    // Coalesce the GPU-path imagePainted() into exactly one queued GUI-thread
    // emission per rendered frame. Set true at the end of each GPU
    // updatePaintNode(); the queued lambda clears it. Mirrors the legacy paint()
    // emit so PreprocessedTerminal's activity/burn-in/renderGate cadence is
    // preserved. Touched on the render thread (set) under the GUI-thread-blocked
    // sync window and on the GUI thread (clear) — never concurrently.
    bool _gpuImagePaintedQueued = false;

    double _lastOutputMs = 0;   // lastOutputMs()

public:
    static void setTransparencyEnabled(bool enable)
    {
        HAVE_TRANSPARENCY = enable;
    }
    bool fullCursorHeight() const;
};

class AutoScrollHandler : public QObject
{
Q_OBJECT

public:
    AutoScrollHandler(QWidget* parent);
protected:
    void timerEvent(QTimerEvent* event) override;
    bool eventFilter(QObject* watched,QEvent* event) override;
private:
    QWidget* widget() const { return static_cast<QWidget*>(parent()); }
    int _timerId;
};

class ScrollBar : public QObject
{
Q_OBJECT
public:
    explicit ScrollBar(QObject* parent = nullptr);

    void setRange(int min, int max);
    void setSingleStep(int step);
    void setPageStep(int step);
    void setValue(int value);
    int value() const;
    int minimum() const;
    int maximum() const;

    bool isHidden() const;
    void hide();
    void show();
    void setVisible(bool vis);

    int width() const;
    QSize sizeHint() const;
    void resize(int w, int h);
    void move(const QPoint&); // no-op placeholder

    void setCursor(Qt::CursorShape); // no-op
    void setPalette(const QPalette&); // no-op
    void setAutoFillBackground(bool); // no-op
    void setAttribute(Qt::WidgetAttribute); // no-op
    bool underMouse() const;
    bool isTransient() const { return false; }
    void handleEvent(QEvent*); // no-op hook

Q_SIGNALS:
    void valueChanged(int value);

private:
    int m_minimum{0};
    int m_maximum{0};
    int m_value{0};
    int m_singleStep{1};
    int m_pageStep{0};
    int m_width{0};
    int m_height{0};
    bool m_hidden{false};
};

}

#endif // TERMINALDISPLAY_H
