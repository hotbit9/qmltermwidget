/*
    This file is part of Konsole, an X terminal.

    Copyright (C) 2007 by Robert Knight <robertknight@gmail.com>
    Copyright (C) 1997,1998 by Lars Doelle <lars.doelle@on-line.de>

    Rewritten for QT4 by e_k <e_k at users.sourceforge.net>, Copyright (C)2008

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

#ifndef SESSION_H
#define SESSION_H

#include <QList>
#include <QStringList>
#include <QVariant>
#include <QElapsedTimer>

#include "PtyInterface.h"
#include "PromptSourceTags.h"
#include "Emulation.h"
#include "History.h"
#include "ProcessInfo.h"

namespace Konsole {

class Emulation;
class PtyInterface;
class TerminalDisplay;

/**
 * Represents a terminal session consisting of a pseudo-teletype and a terminal emulation.
 * The pseudo-teletype (or PTY) handles I/O between the terminal process and Konsole.
 * The terminal emulation ( Emulation and subclasses ) processes the output stream from the
 * PTY and produces a character image which is then shown on views connected to the session.
 *
 * Each Session can be connected to one or more views by using the addView() method.
 * The attached views can then display output from the program running in the terminal
 * or send input to the program in the terminal in the form of keypresses and mouse
 * activity.
 */
class Session : public QObject {
    Q_OBJECT

public:
    Q_PROPERTY(QString name READ nameTitle)
    Q_PROPERTY(int processId READ processId)
    Q_PROPERTY(QString keyBindings READ keyBindings WRITE setKeyBindings)
    Q_PROPERTY(QSize size READ size WRITE setSize)

    /**
     * Constructs a new session.
     *
     * To start the terminal process, call the run() method,
     * after specifying the program and arguments
     * using setProgram() and setArguments()
     *
     * If no program or arguments are specified explicitly, the Session
     * falls back to using the program specified in the SHELL environment
     * variable.
     *
     * @param usePersistentPty If true, uses PersistentPty (daemon-backed) instead of local Pty.
     */
    Session(bool usePersistentPty = false, QObject* parent = nullptr);
    ~Session() override;

    /**
     * Returns true if the session is currently running.  This will be true
     * after run() has been called successfully.
     */
    bool isRunning() const;

    /**
     * Sets the profile associated with this session.
     *
     * @param profileKey A key which can be used to obtain the current
     * profile settings from the SessionManager
     */
    void setProfileKey(const QString & profileKey);
    /**
     * Returns the profile key associated with this session.
     * This can be passed to the SessionManager to obtain the current
     * profile settings.
     */
    QString profileKey() const;

    /**
     * Adds a new view for this session.
     *
     * The viewing widget will display the output from the terminal and
     * input from the viewing widget (key presses, mouse activity etc.)
     * will be sent to the terminal.
     *
     * Views can be removed using removeView().  The session is automatically
     * closed when the last view is removed.
     */
    void addView(TerminalDisplay * widget);
    /**
     * Removes a view from this session.  When the last view is removed,
     * the session will be closed automatically.
     *
     * @p widget will no longer display output from or send input
     * to the terminal
     */
    void removeView(TerminalDisplay * widget);

    /**
     * Returns the views connected to this session
     */
    QList<TerminalDisplay *> views() const;

    /**
     * Returns the terminal emulation instance being used to encode / decode
     * characters to / from the process.
     */
    Emulation * emulation() const;

    /**
     * Returns the environment of this session as a list of strings like
     * VARIABLE=VALUE
     */
    QStringList environment() const;
    /**
     * Sets the environment for this session.
     * @p environment should be a list of strings like
     * VARIABLE=VALUE
     */
    void setEnvironment(const QStringList & environment);

    /** Returns the unique ID for this session. */
    int sessionId() const;

    /**
     * Return the session title set by the user (ie. the program running
     * in the terminal), or an empty string if the user has not set a custom title
     */
    QString userTitle() const;

    /**
     * This enum describes the contexts for which separate
     * tab title formats may be specified.
     */
    enum TabTitleContext {
        /** Default tab title format */
        LocalTabTitle,
        /**
         * Tab title format used session currently contains
         * a connection to a remote computer (via SSH)
         */
        RemoteTabTitle
    };
    /**
     * Sets the format used by this session for tab titles.
     *
     * @param context The context whose format should be set.
     * @param format The tab title format.  This may be a mixture
     * of plain text and dynamic elements denoted by a '%' character
     * followed by a letter.  (eg. %d for directory).  The dynamic
     * elements available depend on the @p context
     */
    void setTabTitleFormat(TabTitleContext context , const QString & format);
    /** Returns the format used by this session for tab titles. */
    QString tabTitleFormat(TabTitleContext context) const;


    /** Returns the arguments passed to the shell process when run() is called. */
    QStringList arguments() const;
    /** Returns the program name of the shell process started when run() is called. */
    QString program() const;

    /**
     * Sets the command line arguments which the session's program will be passed when
     * run() is called.
     */
    void setArguments(const QStringList & arguments);
    /** Sets the program to be executed when run() is called. */
    void setProgram(const QString & program);

    /** Returns the session's current working directory. */
    QString initialWorkingDirectory() {
        return _initialWorkingDir;
    }

    /**
     * Sets the initial working directory for the session when it is run
     * This has no effect once the session has been started.
     */
    void setInitialWorkingDirectory( const QString & dir );

    /**
     * Sets the type of history store used by this session.
     * Lines of output produced by the terminal are added
     * to the history store.  The type of history store
     * used affects the number of lines which can be
     * remembered before they are lost and the storage
     * (in memory, on-disk etc.) used.
     */
    void setHistoryType(const HistoryType & type);
    /**
     * Returns the type of history store used by this session.
     */
    const HistoryType & historyType() const;
    /**
     * Clears the history store used by this session.
     */
    void clearHistory();

    /**
     * Clear History: the lines above the screen go, here and in the daemon's
     * copy, which an attach or a relaunch replays; the screen stays as it is
     * and the program goes on. canClearHistory() is whether every copy can be
     * cleared now: none is kept apart from this one, or the daemon keeping
     * one can clear it. clearHistoryKeepingScreen() returns false, changing
     * nothing, when it cannot.
     */
    bool canClearHistory() const;
    bool clearHistoryKeepingScreen();

    /**
     * Enables monitoring for activity in the session.
     * This will cause notifySessionState() to be emitted
     * with the NOTIFYACTIVITY state flag when output is
     * received from the terminal.
     */
    void setMonitorActivity(bool);
    /** Returns true if monitoring for activity is enabled. */
    bool isMonitorActivity() const;

    /**
     * Enables monitoring for silence in the session.
     * This will cause notifySessionState() to be emitted
     * with the NOTIFYSILENCE state flag when output is not
     * received from the terminal for a certain period of
     * time, specified with setMonitorSilenceSeconds()
     */
    void setMonitorSilence(bool);
    /**
     * Returns true if monitoring for inactivity (silence)
     * in the session is enabled.
     */
    bool isMonitorSilence()  const;
    /** See setMonitorSilence() */
    void setMonitorSilenceSeconds(int seconds);

    /**
     * Sets the key bindings used by this session.  The bindings
     * specify how input key sequences are translated into
     * the character stream which is sent to the terminal.
     *
     * @param id The name of the key bindings to use.  The
     * names of available key bindings can be determined using the
     * KeyboardTranslatorManager class.
     */
    void setKeyBindings(const QString & id);
    /** Returns the name of the key bindings used by this session. */
    QString keyBindings() const;

    /**
     * This enum describes the available title roles.
     */
    enum TitleRole {
        /** The name of the session. */
        NameRole,
        /** The title of the session which is displayed in tabs etc. */
        DisplayedTitleRole
    };

    /** Sets the session's title for the specified @p role to @p title. */
    void setTitle(TitleRole role , const QString & title);
    /** Returns the session's title for the specified @p role. */
    QString title(TitleRole role) const;
    /** Convenience method used to read the name property.  Returns title(Session::NameRole). */
    QString nameTitle() const {
        return title(Session::NameRole);
    }

    /** Sets the name of the icon associated with this session. */
    void setIconName(const QString & iconName);
    /** Returns the name of the icon associated with this session. */
    QString iconName() const;

    /** Sets the text of the icon associated with this session. */
    void setIconText(const QString & iconText);
    /** Returns the text of the icon associated with this session. */
    QString iconText() const;

    /** Flag if the title/icon was changed by user/shell. */
    bool isTitleChanged() const;

    /** Specifies whether a utmp entry should be created for the pty used by this session. */
    void setAddToUtmp(bool);

    /** Sends the specified @p signal to the terminal process. */
    bool sendSignal(int signal);

    /**
     * Specifies whether to close the session automatically when the terminal
     * process terminates.
     */
    void setAutoClose(bool b) {
        _autoClose = b;
    }

    /**
     * Sets whether flow control is enabled for this terminal
     * session.
     */
    void setFlowControlEnabled(bool enabled);

    /** Returns whether flow control is enabled for this terminal session. */
    bool flowControlEnabled() const;

    /**
     * Sends @p text to the current foreground terminal program.
     */
    void sendText(const QString & text) const;
    /// sendText() without the scroll-to-bottom side effect of a real keypress.
    /// See Emulation::sendTextSynthetic().
    void sendTextSynthetic(const QString & text) const;

    void sendKeyEvent(QKeyEvent* e) const;

    /**
     * Returns the process id of the terminal process.
     * This is the id used by the system API to refer to the process.
     */
    int processId() const;

    /**
     * Returns the process id of the terminal's foreground process.
     * This is initially the same as processId() but can change
     * as the user starts other programs inside the terminal.
     */
    int foregroundProcessId() const;

    /**
     * Returns the name of the terminal's foreground process.
     */
    QString foregroundProcessName();

    /**
     * Returns a display label for the foreground process.
     * For SSH, returns "user@host"; otherwise returns the process name.
     */
    QString foregroundProcessLabel();

    /**
     * The foreground program as a person would call it: the process name, or,
     * when that is node, bun or deno, the name of the script it runs (its first
     * argument that is not a flag), so that a tool installed as a script is
     * named as the tool. Names the AI command-line program in a tab the way
     * the daemon does. Empty when there is no foreground process to read.
     */
    QString foregroundProgram();

    /**
     * Returns the current working directory of the process.
     */
    QString currentDir();
    bool shouldDeferResize(int lines, int columns);

    /**
     * Returns SSH connection info (host, user, port) if the foreground
     * process is ssh. Returns an empty map otherwise.
     */
    QVariantMap sshConnectionInfo();

    /**
     * Queues text to be sent after a shell prompt is detected in the
     * terminal output. Used for "Open in New Pane" over SSH: opens a
     * plain SSH connection and sends the queued text (e.g. `cd /path`)
     * once the remote shell prompt appears. Prompt detection checks
     * the first and last character of each line for prompt characters.
     *
     * @param promptChars Characters to match as prompt endings (e.g. "$#%>").
     *        If empty, defaults to "$#%>".
     *
     * If Ctrl+C is pressed while waiting, the shell process is killed
     * and the pane auto-closes.
     */
    void sendTextOnceReady(const QString &text, const QString &promptChars = QString());

    /** Returns the terminal session's window size in lines and columns. */
    QSize size();
    /**
     * Emits a request to resize the session to accommodate
     * the specified window size.
     *
     * @param size The size in lines and columns to request.
     */
    void setSize(const QSize & size);

    /**
     * Sets whether the session has a dark background or not.  The session
     * uses this information to set the COLORFGBG variable in the process's
     * environment, which allows the programs running in the terminal to determine
     * whether the background is light or dark and use appropriate colors by default.
     *
     * This has no effect once the session is running.
     */
    void setDarkBackground(bool darkBackground);
    /**
     * Returns true if the session has a dark background.
     * See setDarkBackground()
     */
    bool hasDarkBackground() const;

    /**
     * Attempts to get the shell program to redraw the current display area.
     * This can be used after clearing the screen, for example, to get the
     * shell to redraw the prompt line.
     */
    void refresh();

    /**
     * Returns a pty slave file descriptor.
     * This can be used for display and control
     * a remote terminal.
     */
    int getPtySlaveFd() const;

    /**
     * Returns the daemon session UUID if using PersistentPty, empty string otherwise.
     */
    QString daemonSessionId() const;

    /**
     * Returns the terminal's RENDERED conversation as plain UTF-8 text (escape
     * codes / colors already resolved by the emulator). Decodes the most
     * recent @p maxLines lines of the CURRENT screen (history + visible, or the
     * alt screen for a fullscreen TUI). Used to fingerprint a `claude` session
     * so the daemon can match it against the local Claude .jsonl transcripts.
     * @p maxLines <= 0 returns the entire current screen + history.
     */
    QString getRecentPlainText(int maxLines) const;

    /**
     * Returns the daemon-reported creation time (UNIX seconds) of the live
     * PersistentPty session, or 0 if unknown / not a persistent session.
     */
    qint64 daemonCreatedAt() const;

    /**
     * Stage the ORIGINAL creation time (UNIX seconds) so the next
     * CREATE_WITH_SCROLLBACK restore-recreate preserves it. Must be called
     * before run(); no-op for non-persistent sessions.
     */
    void setRestoreCreatedAt(qint64 createdAt);

    /**
     * Switches the session's Pty backend before run() is called.
     * Must be called before startShellProgram(). If the session is already
     * running, this has no effect.
     */
    void setUsePersistentPty(bool persistent);

    /**
     * Returns whether a remote client currently owns this session's PTY size.
     */
    bool remoteOwnsSize() const;

    /**
     * Returns whether a remote client attached to this session has its app in
     * the foreground -- the session's output is on someone's screen.
     */
    bool remoteWatching() const;

    /**
     * Returns the device name of the remote controller, or empty string.
     */
    QString remoteControllerName() const;

    /**
     * Returns who typed the prompts Claude Code was given in this session,
     * oldest first, as the daemon keeps them; empty without a daemon session.
     */
    QVector<PromptSource> promptSources() const;

    /**
     * Sends a session-scoped restore-control request to the daemon.
     */
    void restoreSessionControl();

    /**
     * Attaches to an existing daemon session by UUID.
     * Returns 0 on success, negative on failure.
     */
    int attachToSession(const QString &sessionId);

    /**
     * Replays raw terminal data through the emulator to restore scrollback.
     * Calls _emulation->receiveData() directly, bypassing onReceiveBlock()
     * to avoid _checkForPrompt side effects.
     *
     * @param data Raw terminal output bytes to replay.
     * @param rows Terminal height at time of capture.
     * @param cols Terminal width at time of capture.
     */
    void feedScrollback(const QByteArray &data, int rows, int cols);

    /**
     * Forces the terminal cursor visible. Convenience slot for the
     * PersistentPty::replayEnded signal — corrects the case where replayed
     * scrollback ended with a hide-cursor (\e[?25l) and no matching show,
     * e.g. when the previous session died while a TUI app (vim, htop, etc.)
     * had the cursor hidden. Equivalent to handleCursorVisibility(true).
     */
    void forceShowCursor();

    /**
     * Drops OSC title updates queued on the Vt102Emulation 20ms debounce
     * timer so historical titles can't fire after the replay guard clears.
     * Slot for PersistentPty::replayEnded.
     */
    void discardReplayTitles();

    /**
     * Feeds an explicit cursor-visibility state to the emulator via DECTCEM
     * (\e[?25h / \e[?25l) so an out-of-band daemon notification can correct
     * the local emulator's cursor state after replay. The sequence is routed
     * through receiveData() (not setMode()) to keep the emulator's mode
     * table, signals, and screen dirty tagging consistent.
     */
    void handleCursorVisibility(bool visible);

    /**
     * Captures the current scrollback ring buffer from PersistentPty.
     * Returns empty QByteArray if not using PersistentPty or buffer is empty.
     */
    QByteArray captureScrollback() const;

    /**
     * Captures the live emulator cursor/scroll-region state used to seed
     * remote byte-stream scrollback replay.
     * Payload is six u16 LE fields: row, col, scrollTop, scrollBottom, rows, cols.
     */
    QByteArray captureScrollbackStatePayload() const;

    /**
     * Captures the most recent history rows as a serialized cell grid for
     * rendered-scrollback forwarding to remote clients. Encoded per the
     * PUSH_SCROLLBACK_RENDERED wire format:
     *   [4B row_count LE][2B cols LE]
     *   [rows...]   each: [2B cell_count LE][1B flags][cells...]
     *   [cells...]  each: [4B codepoint LE][1B attrs][1B wide_flags]
     *                     [1B fg_kind][fg_data][1B bg_kind][bg_data]
     * Caps at @p maxRows (default kDefaultRenderedScrollbackRows). Returns a valid
     * 6-byte header [row_count=0][cols] when history is empty so the daemon
     * forwards a non-empty payload — clients reject sub-header payloads as
     * malformed and falls back to stale .enc bytes otherwise.
     */
    /// True while a fullscreen program holds the ALTERNATE screen. Used to tell a
    /// genuinely-cleared scrollback apart from a transient empty capture.
    bool isOnAlternateScreen() const;

    QByteArray captureRenderedScrollback(int maxRows = kDefaultRenderedScrollbackRows) const;

    /**
     * Captures the active screen as a serialized cell grid for
     * MSG_PUSH_ACTIVE_SCREEN_SEED_AUTH. Encoded as:
     *   [36B session_id][8B epoch][8B sequence][8B applies_after_output_seq]
     *   [2B rows][2B cols][2B cursor_row][2B cursor_col]
     *   [rows...]   each: [2B cell_count][cells...]
     *   [cells...]  same per-cell encoding as captureRenderedScrollback().
     * If @p blankRemoteOnlyRows is true, rows below the local Mac view are
     * serialized as blank cells on the primary screen. This is used for the
     * initial remote attach seed where remote-inflated hidden rows may still
     * contain stale primary-screen cells from an earlier geometry.
     *
     * Returns empty QByteArray if there is no PersistentPty session id or
     * no active Screen available.
     */
    QByteArray captureActiveScreenSeed(uint64_t epoch,
                                       uint64_t sequence,
                                       uint64_t appliesAfterOutputSeq,
                                       bool blankRemoteOnlyRows = false) const;

    /**
     * Mac-authoritative scrollback push: serializes only the LAST @p rowCount
     * rows of the primary screen's HistoryScroll, in the same wire format as
     * captureRenderedScrollback(). Used by PersistentPty/DaemonClient to send
     * a DELTA_APPEND push containing the rows committed during one PTY-read
     * flush. Returns empty when @p rowCount <= 0 or there is no history.
     *
     * @p rowCount is the number of rows to ship — typically the rowsAdded
     * delta reported by Emulation::historyAppended(). The caller is responsible
     * for clamping rowCount to a reasonable bound; this function does its own
     * 14 MB byte-budget safety net (inherited from captureRenderedScrollback).
     */
    QByteArray captureAppendedRows(int rowCount) const;

    /**
     * Captures cell-format scrollback for on-disk (.enc) persistence. The
     * returned blob is the cell payload from captureRenderedScrollback() with
     * a 16-byte magic prefix ("CRTPLUS_CELLS_V1\0") so feedScrollback() can
     * dispatch between legacy raw-byte .enc and the new cell format. The
     * cell row count is uncapped (uses a high cap) so we don't truncate
     * recently-captured history during save. Returns an empty QByteArray
     * when there's nothing to save.
     */
    QByteArray captureRenderedScrollbackForPersist() const;

    /**
     * Inject pre-rendered scrollback rows directly into the primary screen's
     * HistoryScroll. The payload format matches captureRenderedScrollback()
     * (without the magic prefix). No bytes pass through the emulator; the
     * cursor / visible screen state is left unchanged. Used by feedScrollback
     * when the .enc decrypted blob carries the cell magic.
     */
    void feedRenderedScrollback(const QByteArray &cellPayload);

    /**
     * After an attach to a session the daemon kept: puts before history the
     * rows of @p data -- the pane's saved .enc, as
     * captureRenderedScrollbackForPersist() makes it -- that the daemon's
     * replay does not hold, the rows both have once (Screen::keepOlderHistory).
     * The replay begins after them when the daemon was started again since
     * they were seen (the .enc's rows then go back into the pane alone,
     * feedScrollback()) or when its ring went round. Waits for the replay to
     * end when it has not; a legacy byte .enc is left out.
     */
    void keepOlderScrollback(const QByteArray &data);

    /**
     * Returns true if the scrollback ring buffer has been written to since
     * the last clearScrollbackDirty() call. Not while a replay is under way,
     * whose older rows are in the saved copy alone until it has ended
     * (keepOlderScrollback()): a save then would write that over without them.
     */
    bool scrollbackDirty() const;

    /**
     * Clears the scrollback dirty flag after a successful save.
     */
    void clearScrollbackDirty();

public slots:

    /**
     * Starts the terminal session.
     *
     * This creates the terminal process and connects the teletype to it.
     */
    void run();

    /**
     * Starts the terminal session for "as is" PTY
     * (without the direction a data to internal terminal process).
     * It can be used for control or display a remote/external terminal.
     */
    void runEmptyPTY();

    /**
     * Closes the terminal session.  This sends a hangup signal
     * (SIGHUP) to the terminal process and causes the done(Session*)
     * signal to be emitted.
     */
    void close();

    /**
     * Changes the session title or other customizable aspects of the terminal
     * emulation display. For a list of what may be changed see the
     * Emulation::titleChanged() signal.
     */
    void setUserTitle( int, const QString & caption );

signals:

    /** Emitted when the terminal process starts. */
    void started();

    /**
     * Emitted when the terminal process exits.
     */
    void finished();

    /**
     * Emitted when output is received from the terminal process.
     */
    void receivedData( const QString & text );

    /** Emitted when the session's title has changed. */
    void titleChanged();

    /** Emitted when the session's profile has changed. */
    void profileChanged(const QString & profile);

    /**
     * Emitted when the activity state of this session changes.
     *
     * @param state The new state of the session.  This may be one
     * of NOTIFYNORMAL, NOTIFYSILENCE or NOTIFYACTIVITY
     */
    void stateChanged(int state);

    /** Emitted when a bell event occurs in the session. */
    void bellRequest( const QString & message );

    /**
     * Requests that the color the text for any tabs associated with
     * this session should be changed;
     *
     * TODO: Document what the parameter does
     */
    void changeTabTextColorRequest(int);

    /**
     * Requests that the background color of views on this session
     * should be changed.
     */
    void changeBackgroundColorRequest(const QColor &);

    /** TODO: Document me. */
    void openUrlRequest(const QString & url);

    /**
     * Emitted when the terminal process requests a change
     * in the size of the terminal window.
     *
     * @param size The requested window size in terms of lines and columns.
     */
    void resizeRequest(const QSize & size);

    /**
     * Emitted when a profile change command is received from the terminal.
     *
     * @param text The text of the command.  This is a string of the form
     * "PropertyName=Value;PropertyName=Value ..."
     */
    void profileChangeCommandReceived(const QString & text);

    /**
     * Emitted when the flow control state changes.
     *
     * @param enabled True if flow control is enabled or false otherwise.
     */
    void flowControlEnabledChanged(bool enabled);

    /**
     * Broker for Emulation::cursorChanged() signal
     */
    void cursorChanged(Emulation::KeyboardCursorShape cursorShape, bool blinkingCursorEnabled);

    /**
     * Broker for Emulation::cursorVisibilityChanged() signal (DECTCEM)
     */
    void cursorVisibilityChanged(bool visible);

    void sessionIdChanged();
    void sessionReattached();

    void fontDataRequested(const QString &fontName);

    void remoteControlChanged(bool remoteOwns, const QString &deviceName);
    void promptSourcesChanged();

    void silence();
    void activity();

    /**
     * Mac-authoritative scrollback: relayed from Emulation::historyAppended.
     * Fires after a PTY-read flush (or any other batch of receiveChar calls)
     * when the primary screen's HistoryScroll has grown by @p rowsAdded
     * rows. PersistentPty connects to it and forwards a DELTA_APPEND push
     * to the daemon, which fans it out to attached remote clients.
     */
    void historyAppended(int rowsAdded, int totalLines);

    /**
     * Mac-authoritative scrollback: relayed from Emulation::historyRebuilt.
     * Fires after a non-append HistoryScroll mutation (resize column reflow,
     * \\e[3J clearHistory, scroll-type swap, or ring-buffer rotation that
     * dropped the oldest line). PersistentPty bumps its push epoch and
     * issues a SNAPSHOT in response.
     */
    void historyRebuilt();

private slots:
    void done(int exitCode, PtyExitStatus exitStatus);

    void onReceiveBlock( const char * buffer, int len );
    void monitorTimerDone();

    void onViewSizeChange(int height, int width);
    void onEmulationSizeChange(QSize);

    void activityStateSet(int);

    //automatically detach views from sessions when view is destroyed
    void viewDestroyed(QObject * view);

    // A slot so KSession::syncTerminalSize() and QTermWidget::syncTerminalSize()
    // can reach it by name through QMetaObject::invokeMethod: as a plain method
    // that call found nothing, and the size resync after a restore never ran.
    void updateTerminalSize();

private:
    void flushDeferredResize();
    void snapTrackingViewsToBottom();
    // Computes max(localLines, _remotePtyRows) with _remotePtyRows capped at
    // MAX_REMOTE_DRIVEN_ROWS. Gated on _remotePtyRows > 0. See the detailed
    // comment in the implementation.
    int effectiveEmulationLines(int localLines) const;
    // Captures per-view "is at the live edge" flags BEFORE a resize that
    // may change the emulator row count. Use the result with
    // snapTrackingViewsToBottomByFlags AFTER the resize.
    QList<bool> captureViewsAtEndOfOutput() const;
    // Re-pins views that were at the live edge pre-resize. Views that were
    // scrolled back reading history are intentionally left alone.
    void snapTrackingViewsToBottomByFlags(const QList<bool> &wasAtEnd);
    // Returns true only when a resize transitions into or out of a
    // remote-inflated emulator height. Plain local-only resizes should keep
    // the existing viewport behavior and must not force a bottom snap.
    bool shouldRepinTrackingViewsAfterResize(bool hadRemoteInflation,
                                             bool hasRemoteInflation) const;
    bool shouldDeferResizeCommit(int lines, int columns);
    void setViewResizeFrozen(bool frozen);
    bool updateForegroundProcessInfo();
    /** Scans PTY output for shell prompt characters to trigger deferred text sending. */
    void _checkForPrompt(const char *buf, int len);
    /** Reconnects all PtyInterface signals after pty replacement (graceful degradation). */
    void _connectPtySignals();
    /** True while the PersistentPty is digesting daemon replay or local feedScrollback bytes. */
    bool _isReplayingScrollback() const;
    /** Puts in what keepOlderScrollback() holds, once. */
    void putOlderScrollback();
    WId windowId() const;

    int            _uniqueIdentifier;

    PtyInterface  *_shellProcess;
    Emulation  *  _emulation;

    QList<TerminalDisplay *> _views;

    bool           _monitorActivity;
    bool           _monitorSilence;
    bool           _notifiedActivity;
    bool           _masterMode;
    bool           _autoClose;
    bool           _wantedClose;
    QTimer    *    _monitorTimer;
    QTimer    *    _resizeTimer;

    int            _silenceSeconds;

    QString        _nameTitle;
    QString        _displayTitle;
    QString        _userTitle;

    QString        _localTabTitleFormat;
    QString        _remoteTabTitleFormat;

    QString        _iconName;
    QString        _iconText; // as set by: echo -en '\033]1;IconText\007
    bool           _isTitleChanged; ///< flag if the title/icon was changed by user
    bool           _addToUtmp;
    bool           _flowControl;
    bool           _fullScripting;

    QString        _program;
    QStringList    _arguments;

    QStringList    _environment;
    int            _sessionId;

    QString        _initialWorkingDir;

    // Color/Font Changes by ESC Sequences

    QColor         _modifiedBackground; // as set by: echo -en '\033]11;Color\007

    QString        _profileKey;

    bool _hasDarkBackground;

    ProcessInfo *_foregroundProcessInfo;
    int _foregroundPid;
    // Throttles the syscall-heavy ProcessInfo::update() (proc_name + 2x sysctl
    // KERN_PROCARGS2 + proc_pidinfo) on the GUI thread. During streaming the
    // foreground pid is constant, so the pid-stable early-out in
    // updateForegroundProcessInfo() does not fire and currentDir()/title polling
    // would otherwise re-run all 3 syscalls up to ~50x/sec. We cache the last
    // refresh time and skip the update when it ran <500ms ago for the SAME pid.
    // A pid change forces an immediate fresh read (new fg process never stale).
    // GUI-thread-only: all callers reach here via KSession Q_PROPERTY accessors
    // or shouldDeferResizeCommit() (resize commit), so no locking is needed.
    QElapsedTimer _foregroundInfoTimer;
    static int lastSessionId;
    int ptySlaveFd;

    bool _usePersistentPty;

    // Prompt detection state for sendTextOnceReady()
    QString _pendingReadyText;   // Text queued to send after prompt is detected
    QByteArray _promptBuffer;    // Accumulates PTY output for prompt scanning
    QByteArray _olderScrollback; // keepOlderScrollback()'s rows until the replay has ended
    QList<QByteArray> _promptTokens; // Tokens to match at start/end of prompt line
    bool _waitingForPrompt;      // True while watching for a shell prompt
    int _scrollPendingCount;     // Remaining onReceiveBlock calls to scroll on
    QSize _deferredShellResize;  // Full terminal resize held while idle at a shell prompt
    bool _hasEstablishedTerminalSize;
    bool _shouldSnapViewsOnInitialSizeEstablish;  // Only true for attach/replay paths
    bool _remoteInflatedEmulationActive;  // True when emulation rows exceed local view due to remote PTY rows
    QString _lastKnownForegroundProcessName;
    bool _lastKnownForegroundWasInteractiveShell;
};

/**
 * Provides a group of sessions which is divided into master and slave sessions.
 * Activity in master sessions can be propagated to all sessions within the group.
 * The type of activity which is propagated and method of propagation is controlled
 * by the masterMode() flags.
 */
class SessionGroup : public QObject {
    Q_OBJECT

public:
    /** Constructs an empty session group. */
    SessionGroup();
    /** Destroys the session group and removes all connections between master and slave sessions. */
    ~SessionGroup() override;

    /** Adds a session to the group. */
    void addSession( Session * session );
    /** Removes a session from the group. */
    void removeSession( Session * session );

    /** Returns the list of sessions currently in the group. */
    QList<Session *> sessions() const;

    /**
     * Sets whether a particular session is a master within the group.
     * Changes or activity in the group's master sessions may be propagated
     * to all the sessions in the group, depending on the current masterMode()
     *
     * @param session The session whose master status should be changed.
     * @param master True to make this session a master or false otherwise
     */
    void setMasterStatus( Session * session , bool master );
    /** Returns the master status of a session.  See setMasterStatus() */
    bool masterStatus( Session * session ) const;

    /**
     * This enum describes the options for propagating certain activity or
     * changes in the group's master sessions to all sessions in the group.
     */
    enum MasterMode {
        /**
         * Any input key presses in the master sessions are sent to all
         * sessions in the group.
         */
        CopyInputToAll = 1
    };

    /**
     * Specifies which activity in the group's master sessions is propagated
     * to all sessions in the group.
     *
     * @param mode A bitwise OR of MasterMode flags.
     */
    void setMasterMode( int mode );
    /**
     * Returns a bitwise OR of the active MasterMode flags for this group.
     * See setMasterMode()
     */
    int masterMode() const;

private:
    void connectPair(Session * master , Session * other) const;
    void disconnectPair(Session * master , Session * other) const;
    void connectAll(bool connect);
    QList<Session *> masters() const;

    // maps sessions to their master status
    QHash<Session *,bool> _sessions;

    int _masterMode;
};

}

#endif
