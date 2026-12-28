/*
    This file is part of Konsole QML plugin,
    which is a terminal emulator from KDE.

    Copyright 2013      by Dmitry Zagnoyko <hiroshidi@gmail.com>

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

#ifndef KSESSION_H
#define KSESSION_H

#include <QElapsedTimer>
#include <QObject>
#include <QStringList>
#include <QSet>
#include <QVariantList>
#include <QVariantMap>

// Konsole
#include "Session.h"
#include "AutoAnswerDetector.h"   // ClaudeTrustState, held by value

class QTimer;

namespace Konsole {
class TerminalDisplay;
class Session;
struct AutoAnswerPhrase;
}

class KSession : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QString  kbScheme  READ  getKeyBindings WRITE setKeyBindings NOTIFY changedKeyBindings)
    Q_PROPERTY(QString  initialWorkingDirectory READ getInitialWorkingDirectory WRITE setInitialWorkingDirectory NOTIFY initialWorkingDirectoryChanged)
    Q_PROPERTY(QString  title READ getTitle WRITE setTitle NOTIFY titleChanged)
    Q_PROPERTY(QString  shellProgram READ getShellProgram WRITE setShellProgram)
    Q_PROPERTY(QStringList  shellProgramArgs READ getShellProgramArgs WRITE setArgs)
    Q_PROPERTY(QString  history READ getHistory)
    // Notes. The daemon is authoritative; these mirror its last accepted value
    // so QML can bind. Writes go through setNote(), never by assigning here --
    // a blind assignment would skip the revision check.
    Q_PROPERTY(QString  note READ note NOTIFY noteChanged)
    Q_PROPERTY(QString  windowNote READ windowNote NOTIFY windowNoteChanged)
    // The revision each note was last accepted at. An editor must capture this
    // when it OPENS and hand it back to setNote(), or a push arriving while the
    // user types would silently license overwriting the newer value.
    Q_PROPERTY(uint     noteRevision READ noteRevision NOTIFY noteChanged)
    Q_PROPERTY(uint     windowNoteRevision READ windowNoteRevision NOTIFY windowNoteChanged)
    Q_PROPERTY(bool     notesSupported READ notesSupported NOTIFY notesSupportedChanged)
    // Whether `note` and `windowNote` are the daemon's word on this connection,
    // so that an empty one means none. See noteKnown().
    Q_PROPERTY(bool     noteKnown READ noteKnown NOTIFY noteKnownChanged)
    Q_PROPERTY(bool     windowNoteKnown READ windowNoteKnown NOTIFY noteKnownChanged)
    Q_PROPERTY(bool hasActiveProcess READ hasActiveProcess)
    Q_PROPERTY(QString foregroundProcessName READ foregroundProcessName)
    Q_PROPERTY(QString foregroundProcessLabel READ foregroundProcessLabel)
    Q_PROPERTY(QString currentDir READ currentDir)
    Q_PROPERTY(QString sessionId READ sessionId NOTIFY sessionIdChanged)
    Q_PROPERTY(bool persistentSession READ persistentSession WRITE setPersistentSession)
    Q_PROPERTY(bool remoteOwnsSize READ remoteOwnsSize NOTIFY remoteControlChanged)
    Q_PROPERTY(bool remoteWatching READ remoteWatching NOTIFY remoteControlChanged)
    Q_PROPERTY(QString remoteControllerName READ remoteControllerName NOTIFY remoteControlChanged)

public:
    KSession(QObject *parent = 0);
    ~KSession();

    QString sessionId() const;
    bool persistentSession() const;
    void setPersistentSession(bool persistent);

public:
    //bool setup();
    void addView(Konsole::TerminalDisplay *display);
    void removeView(Konsole::TerminalDisplay *display);

    int getRandomSeed();
    QString getKeyBindings();

    //look-n-feel, if you don`t like defaults

    //environment
    void setEnvironment(const QStringList & environment);

    //Initial working directory
    void setInitialWorkingDirectory(const QString & dir);
    QString getInitialWorkingDirectory();

    QString getShellProgram() const;
    QStringList getShellProgramArgs() const;

    // History size for scrolling
    void setHistorySize(int lines); //infinite if lines < 0
    int historySize() const;

    QString getHistory() const;

    // Sets whether flow control is enabled
    void setFlowControlEnabled(bool enabled);

    // Returns whether flow control is enabled
    bool flowControlEnabled(void);

    /**
     * Sets whether the flow control warning box should be shown
     * when the flow control stop key (Ctrl+S) is pressed.
     */
    //void setFlowControlWarningEnabled(bool enabled);

    /*! Get all available keyboard bindings
     */
    static QStringList availableKeyBindings();

    //! Return current key bindings
    QString keyBindings();

    QString getTitle();

    /**
     * Returns \c true if the session has an active subprocess running in it
     * spawned from the initial shell.
     */
    bool hasActiveProcess() const;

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
     * Returns the terminal's foreground process group: the shell's at its
     * prompt, else the job it runs. For a session the daemon keeps, the group
     * the daemon last reported. 0 or less when none is known.
     */
    Q_INVOKABLE int foregroundProcessGroup() const;

    bool shouldDeferResize(int lines, int columns);

    /**
     * Returns the current working directory of the process.
     */
    QString currentDir();

    /**
     * Returns SSH connection info (host, user, port) if the foreground
     * process is ssh. Returns an empty map otherwise.
     */
    Q_INVOKABLE QVariantMap sshConnectionInfo();

    /**
     * Explicitly closes (DESTROY) the daemon session.
     * Used for user-initiated close actions (Cmd+W) where the shell should die.
     */
    Q_INVOKABLE void closeSession();

    /**
     * Attaches to an existing daemon session by UUID.
     * Returns 0 on success, -1 on failure.
     */
    Q_INVOKABLE int attachToSession(const QString &uuid);

    /**
     * Queues text to be sent after a shell prompt is detected.
     * Used for sending commands (like cd) after an SSH connection is established.
     * @param promptChars Characters to match as prompt endings (default: "$#%>").
     */
    Q_INVOKABLE void sendTextOnceReady(const QString &text, const QString &promptChars = QString());

    /**
     * Sends the current color table to the daemon for remote client sync.
     * Called from QML when the color scheme changes.
     */
    Q_INVOKABLE void sendColorScheme(const QColor &fontColor, const QColor &backgroundColor, const QColor &frameColor, qreal chromaColor, qreal brightness, qreal bloom, bool preserveAnsiColors);

    /**
     * Sends font info to the daemon for remote client sync.
     * Called from QML when font settings change.
     */
    Q_INVOKABLE void sendFontInfo(const QString &fontName, float baseWidth,
                                  float fontWidth, float lineSpacing,
                                  bool lowResolutionFont, int pixelSize,
                                  bool preserveAnsiColors);

    /**
     * Sends font file data to the daemon for remote client sync.
     * Called from QML when the font changes so the remote client can register the typeface.
     */
    Q_INVOKABLE void sendFontData(const QString &fontName, const QString &fontSource);

    /**
     * Sends a font hash (name + CRC32) to the daemon for cache-based font sync.
     * The remote client checks its cache and only requests full data if needed.
     */
    Q_INVOKABLE void sendFontHash(const QString &fontName, const QString &fontSource);

    /**
     * Sends cursor settings to the daemon for remote client sync.
     * Called from QML when cursor shape, blink, character, or cursor color
     * settings change.
     *
     * The cursor color is appended as an optional, backward-compatible field
     * at the end of the message (older clients that stop parsing earlier are
     * unaffected).  When @p cursorColorValid is false, clients should fall back
     * to drawing the cursor in the default-foreground color.  Only
     * preserveAnsiColors profiles set a valid cursor color; CRT profiles send
     * cursorColorValid == false.
     */
    Q_INVOKABLE void sendCursorSettings(int cursorShape, bool blinkingCursor,
                                        const QString &cursorCharacter,
                                        bool cursorColorValid = false,
                                        const QColor &cursorColor = QColor());

    /**
     * Sends runtime cursor visibility (DECTCEM state) to the daemon.
     * Called when the emulator processes CSI ?25h or CSI ?25l.
     */
    Q_INVOKABLE void sendCursorVisibility(bool visible);

    /// Publish this session's runtime state to remote clients: the
    /// alternate-screen flag (a client that ATTACHES while a fullscreen TUI is
    /// already running never saw the \e[?1049h and cannot infer it) and the
    /// attention flag (the Mac holds an unread badge for this session).
    Q_INVOKABLE void sendSessionRuntimeState();

    /// Set by the UI when this session's unread badge is raised or cleared.
    /// Publishes only on a CHANGE -- badges increment repeatedly and each
    /// increment would otherwise become a wire message.
    ///
    /// The pane owns the badge and the terminal owns this flag, so every place
    /// that rebinds a terminal to a different pane must re-assert it or the two
    /// desynchronise permanently (see SplitPane.qml).
    Q_INVOKABLE void setAttentionFlagged(bool flagged);

    QString note() const { return m_note; }
    QString windowNote() const { return m_windowNote; }
    uint noteRevision() const { return m_noteRevision; }
    uint windowNoteRevision() const { return m_windowNoteRevision; }
    bool notesSupported() const;
    /// False while the daemon has not said, on this connection, what this
    /// session's note is, or while a note is being migrated onto it: an empty
    /// note() is then a guess, not "none". True with no session id or no
    /// connection, where nothing is coming. Any answer to fetchNote() makes
    /// it known, NOT_FOUND included; so does a migration that gives up.
    bool noteKnown() const;
    /// The same for windowNote(). A NOT_FOUND does not make it known: the
    /// daemon answers that until this session's META names its window, and
    /// says what the window's note is once one has.
    bool windowNoteKnown() const;

    /// Replace the note. `expectedRevision` is the revision the DRAFT was based
    /// on -- pass the value read when the editor opened, not the current
    /// property, or a push that lands mid-edit would authorise clobbering it.
    /// A conflicting write is refused and returns via noteRejected() with the
    /// daemon's current text, so the editor can rebase.
    /// Returns the REQUEST ID of the write, or 0 when nothing was sent (no
    /// connection, no capability, or UTF-8 text over NOTE_MAX_BYTES). The caller
    /// holds the only copy of that text, so it needs both facts: whether it went,
    /// and which answer will be its own.
    Q_INVOKABLE uint setNote(bool windowScope, const QString &text, uint expectedRevision);
    /// Ask for the current value; the answer arrives via noteChanged, or
    /// windowNoteChanged for the window scope. Neither fires when the value is
    /// unchanged.
    Q_INVOKABLE void fetchNote(bool windowScope);

    /// Remove the note outright, for a tab or window being closed for good.
    /// Not a clear-to-empty: that leaves a tombstone row behind forever.
    Q_INVOKABLE void deleteNote(bool windowScope);

    /// Copy the SESSION note stored under a previous session id (one id, or the
    /// comma-separated list from pendingNoteMigrationFrom()) onto this session.
    /// The source record is kept; idempotent.
    Q_INVOKABLE void migrateNote(const QString &fromSessionId);

    /// The unconfirmed migration source ids, comma-separated, oldest first, or
    /// empty. Persisted by the app with its session state: after two storage
    /// failures this is the only remaining link between a restored session and
    /// its note, and the saved split tree otherwise records the NEW id, which
    /// has no record of its own.
    /// A LIST because an intermediate session can acquire a note of its own:
    /// A -> B fails, a remote client writes to B, B is then replaced by C.
    /// Migrating only A would leave B's newer note unreachable.
    Q_INVOKABLE QString pendingNoteMigrationFrom() const {
        return m_pendingMigrationFrom.join(QLatin1Char(','));
    }
    bool attentionFlagged() const { return m_attentionFlagged; }

    /// `pane` describes this pane for the META pane block: tabId, index,
    /// count, place, name, autoTitle, main and orchestrator (see
    /// DaemonClient::paneBlock). Returns
    /// 0 when nothing was sent, 1 when the META went out without the block, 2
    /// when it went out with it. frameR/G/B: the frame's color as the app
    /// draws it, 0-255 each, sent with the block; any of them out of range
    /// sends none.
    Q_INVOKABLE int updateSessionMeta(uint32_t windowId, uint16_t tabIndex,
                                       const QString &customTitle,
                                       const QString &customWindowTitle,
                                       const QString &displayTitle = QString(),
                                       int fgR = 0, int fgG = 0, int fgB = 0,
                                       int bgR = 0, int bgG = 0, int bgB = 0,
                                       const QString &windowUuid = QString(),
                                       const QString &windowFounder = QString(),
                                       const QVariantMap &pane = QVariantMap(),
                                       int frameR = -1, int frameG = -1, int frameB = -1);

    Q_INVOKABLE void sendProfileIndex(int index);

    Q_INVOKABLE void sendAutoAnswerPolicy(bool enabled);

    /**
     * Enables/disables APP-SIDE auto-answer for this session (Phase 2). Set from
     * QML alongside sendAutoAnswerPolicy(). When enabled, a scan of the
     * emulator's rendered VISIBLE grid recognizes a live Claude permission box
     * and, on its once-only yes (pointer on option 1, no persistent-grant
     * token), INJECTS the answer, Enter, down THIS session's own PTY via the same
     * input path a user keystroke takes — once per box (fnv1a latch, re-armed
     * when the box leaves the screen), and again on each recheck that finds it
     * still waiting (aaRecheckSoon). The other AIs' prompts are answered the
     * same way. Gated on the tab's foreground program (an AI, or a remote login)
     * and on the phrases the person has on; see runAutoAnswerScan. Disabling
     * immediately stops any further injection (disconnects the trigger, clears
     * the latch). Independent of the daemon push above (works on the local
     * emulator even before the session is bound to a daemon uuid). Every
     * injection is recorded to a durable audit log.
     */
    Q_INVOKABLE void setAutoAnswerEnabled(bool enabled);

    /**
     * Konsole::setAutoAnswerClaudeTrust changed: forget what this session's
     * trust answer kept (a box latched, a key waiting for its look) and, when
     * switched on, look at the screen once for a question already waiting.
     * Not for QML.
     */
    void claudeTrustSwitched(bool on);

    /**
     * Leave a program's repaint out of history (Emulation::setSkipRepaintedHistory):
     * set from QML while an AI tool is in the foreground of this session.
     */
    Q_INVOKABLE void setSkipRepaintedHistory(bool on);

    /**
     * Seed THIS session's enabled trigger phrases from the app-wide settings
     * list's checkbox states (AutoAnswerPhrase::id values). Called once from QML
     * when the session starts.
     *
     * Marks the set as seeded even when the list is EMPTY, so the lazy
     * built-in seeding in runAutoAnswerScan() can never override a deliberately
     * empty or user-narrowed set. Without this, a user-added phrase could never
     * fire: the lazy path only knows the compiled-in ids.
     */
    Q_INVOKABLE void setAutoAnswerEnabledPhrases(const QStringList &phraseIds);
    /// This session's armed phrase ids, sorted -- for echoing the Mac's own seed
    /// to the daemon so the stored per-session value is real rather than inferred.
    Q_INVOKABLE QStringList autoAnswerEnabledPhrases() const;
    /// Echo this session's armed subset to the daemon, so the stored per-session
    /// value is the real one rather than something each client infers from the
    /// global list's defaults.
    Q_INVOKABLE void sendAutoAnswerSessionPhrases(int listVersion);

    /**
     * Returns whether a remote client currently owns this session's PTY size.
     */
    bool remoteOwnsSize() const;

    /**
     * Returns whether a remote client attached to this session has its app in
     * the foreground, so the session's output is on someone's screen.
     */
    bool remoteWatching() const;

    /**
     * Returns the device name of the remote controller, or empty string.
     */
    QString remoteControllerName() const;

    /**
     * Returns who typed the prompts Claude Code was given in this session,
     * oldest first (see Konsole::Session::promptSources()).
     */
    QVector<Konsole::PromptSource> promptSources() const;

    /**
     * Sends a session-scoped restore-control request to the daemon,
     * detaching the remote controller from this session only.
     */
    Q_INVOKABLE void restoreSessionControl();

    /**
     * Forces the underlying PTY size to match the currently visible terminal
     * display. Used after restoring hidden/background terminal views.
     */
    Q_INVOKABLE void syncTerminalSize();

    /**
     * Asks the foreground process to redraw after a terminal size repair.
     */
    Q_INVOKABLE void refresh();

    /**
     * Returns the terminal's RENDERED conversation as plain UTF-8 text (escape
     * codes already resolved). Decodes the most recent @p maxLines lines of the
     * current screen (visible + history, or the alt screen for a fullscreen
     * TUI). Used to build a content fingerprint of a `claude` session so the
     * daemon can deterministically match it against the local Claude .jsonl
     * transcripts. @p maxLines <= 0 returns the whole current screen + history.
     */
    Q_INVOKABLE QString getRecentPlainText(int maxLines = 200) const;

    /**
     * The visible screen with the styles of its characters and the cursor
     * (Emulation::styledScreen()), for reading the draft in an AI tool's input
     * box: { lines, styles, cursorRow, cursorIndex }. Empty without a session.
     */
    Q_INVOKABLE QVariantMap styledScreen() const;

    /**
     * Whether a question of the program in front waits for an answer, a list
     * of options it asks to choose from, as question_on_screen() reads one
     * (shared/prompt_block.h): at the cursor, or over the key hints it is on,
     * or the screen's last list with its key hints under it and nothing more
     * after them but the screen's own rows. Also a menu the program shows
     * with no numbers (its /model), a row pointed at over key hints that name
     * the arrow keys, Return and Escape at the screen's end. For one that
     * must keep its keys out of it.
     */
    Q_INVOKABLE bool questionOnScreen();

    /**
     * The question questionOnScreen() finds, as a person is shown it to
     * answer it. {} for none, or { closed: n } for n questions Codex keeps
     * closed while it works on ("? 1 question / ⇧← to answer"), which take
     * no keys until opened. { asked: true } alone for one whose options can't
     * be listed (find_prompt gives none); else also `options` ([{ label,
     * number, title, note, checked }]: `label` as find_prompt reads it, which
     * tells the options apart, the rest as shown; `checked` only for a box to
     * tick), `pointed` (the index of the option the pointer is on),
     * `numbered`, `text` (what the program shows over the list) and `hints`
     * (the rows under it: its key hints). { asked: true, menu: true } for a
     * menu with no numbers, answered in the terminal.
     */
    Q_INVOKABLE QVariantMap questionAsked();

    /// questionOnScreen() and questionAsked() of a screen given as its rows,
    /// the cursor on row `cursorRow` (-1 for none): what they read, apart
    /// from where it is read from.
    static bool questionOnScreenIn(const QStringList &rows, int cursorRow);
    static QVariantMap questionAskedIn(const QStringList &rows, int cursorRow);

    /**
     * The key Up (or Down) sends here as the program in front asked for it
     * (cursor keys in application mode or not): for one moving a question's
     * pointer as a person's arrow keys would.
     */
    Q_INVOKABLE QString arrowKey(bool up) const;

    /**
     * Keys that answer the question questionAsked() read, as a person's are
     * sent, for one answering it from elsewhere (Chat View's question card).
     * Refused (false) while the auto-answer's last key went less than
     * kQuestionKeysHoldMs ago: the question read may be the one it has just
     * answered, not redrawn yet. Once sent, they keep the auto-answer from
     * this tab for as long, from the last of them: its Enter could take the
     * option the pointer is moving through, or reach what comes after the
     * question answered.
     */
    Q_INVOKABLE bool sendQuestionKeys(const QString &keys);
    /// Longer than a program takes to draw what follows an answer, over ssh
    /// too, and short enough that a box shown after it is still answered soon.
    static constexpr int kQuestionKeysHoldMs = 3000;

    /**
     * Builds a transcript fingerprint from the rendered conversation and sends
     * it to the daemon as MSG_TRANSCRIPT_FINGERPRINT for this session. Invoked
     * by the app in response to the daemon's transcriptFingerprintRequested
     * signal (on-demand, when a remote client wants an unbound claude session's
     * transcript). No-op if not a persistent (daemon) session.
     */
    Q_INVOKABLE void sendTranscriptFingerprint();

    /**
     * Captures the raw scrollback buffer from PersistentPty.
     * Returns empty QByteArray if not using PersistentPty.
     */
    Q_INVOKABLE QByteArray captureScrollback() const;

    /**
     * Captures cell-format scrollback for on-disk persistence (.enc files).
     * The returned blob includes a 16-byte magic prefix so feedScrollback can
     * dispatch between cell-format and legacy raw-byte payloads. Replaces
     * captureScrollback() at the .enc save site so subsequent restarts don't
     * re-feed bytes through a fresh emulator.
     */
    Q_INVOKABLE QByteArray captureRenderedScrollbackForPersist() const;

    /**
     * Replays raw terminal data through the emulator to restore scrollback.
     * @param data Raw terminal output bytes.
     * @param rows Terminal height at time of capture.
     * @param cols Terminal width at time of capture.
     */
    Q_INVOKABLE void feedScrollback(const QByteArray &data, int rows, int cols);

    /**
     * After attachToSession() succeeded: puts before the daemon's replay the
     * rows of the pane's saved .enc that the replay does not hold
     * (Session::keepOlderScrollback()).
     * @param data The decrypted .enc, as captureRenderedScrollbackForPersist() made it.
     */
    Q_INVOKABLE void keepOlderScrollback(const QByteArray &data);

    /** Clear History (Session::canClearHistory(), clearHistoryKeepingScreen()). */
    Q_INVOKABLE bool canClearHistory() const;
    Q_INVOKABLE bool clearHistoryKeepingScreen();

    /**
     * The emulator's screen size: the geometry rendered scrollback is captured
     * at, and so the one to persist for replay. Not the display's terminalSize
     * property -- that only notifies while the pane drives the session size
     * (window active, tab current), so a window never activated since launch
     * keeps reporting its initial 1x1. 0 without a session.
     */
    Q_INVOKABLE int screenLines() const;
    Q_INVOKABLE int screenColumns() const;

    /**
     * Returns true if the scrollback buffer has changed since the last save.
     */
    Q_INVOKABLE bool scrollbackDirty() const;

    /**
     * Clears the scrollback dirty flag after a successful save.
     */
    Q_INVOKABLE void clearScrollbackDirty();

    /**
     * Daemon-reported creation time of this live session (UNIX seconds), or 0
     * if not yet known / not a persistent session. Persisted by the app so a
     * restored session keeps its ORIGINAL age across a daemon restart.
     */
    Q_INVOKABLE qint64 daemonCreatedAt() const;

    /**
     * Stage the ORIGINAL creation time (UNIX seconds) to be preserved on the
     * next restore-recreate (CREATE_WITH_SCROLLBACK). Must be called before
     * startShellProgram(). No-op for non-persistent sessions; 0 leaves the
     * daemon to stamp the current time (normal new-session behavior).
     */
    Q_INVOKABLE void setRestoreCreatedAt(qint64 createdAt);

signals:
    void started();
    void finished();
    void copyAvailable(bool);

    void termGetFocus();
    void termLostFocus();

    void termKeyPressed(QKeyEvent *, bool);

    void changedKeyBindings(QString kb);

    void titleChanged();

    void historySizeChanged();

    void initialWorkingDirectoryChanged();

    void sessionIdChanged();

    void fontDataRequested(const QString &fontName);

    void remoteControlChanged();
    void promptSourcesChanged();
    /// This pane's shell was replaced IN PLACE by a new daemon session (the
    /// crash / daemon-disconnect auto-restart path). The pane survives, so the
    /// UI must reset any unread badge rather than carry it onto a different
    /// session.
    void sessionReplaced();
    /// The AI tool that owns this tab read it and acknowledged its attention
    /// (MSG_TAB_READ_ACK_REQ). The pane clears its badge as when the person looks
    /// at it. Emitted synchronously, so the clear reaches the daemon before the
    /// answer does.
    void attentionAcknowledged();
    void noteChanged();
    void notesSupportedChanged();
    void windowNoteChanged();
    void noteKnownChanged();
    /// A write this app sent came back refused. `requestId` identifies WHICH
    /// write, so a caller holding several drafts retires exactly the right one.
    /// `status` is a NoteStatus and `windowScope` the note it targeted;
    /// `currentText` is the daemon's value at the time of the refusal (empty for
    /// a status that carries no value) and `sessionId` the session it belongs
    /// to, so a caller holding a draft can match it and offer the two side by
    /// side.
    void noteRejected(int requestId, int status, bool windowScope,
                      const QString &currentText, const QString &sessionId);
    /// A write this app sent was accepted. The counterpart of noteRejected: with
    /// both, a pending draft always ends -- no timeout has to guess for it.
    void noteAccepted(int requestId, bool windowScope, const QString &sessionId);
    /// The connection dropped with these writes unanswered. They will never be
    /// answered now, so the caller must recover their text.
    void noteWritesAbandoned(const QVariantList &requestIds);
    /// Emitted when a migration is finally resolved. `ok` false means every
    /// attempt failed and pendingNoteMigrationFrom() must be persisted.
    void noteMigrationFinished(bool ok);

    void profileSelectRequested(int profileIndex, int listVersion);

    void sessionMetaReceived(const QString &customTitle, const QString &customWindowTitle);

    /// A remote client named this session's pane (MSG_PANE_RENAME); empty gives
    /// it its automatic name back. Emitted only for this session.
    void paneRenameRequested(const QString &name);

    /// A remote client dragged this session's TAB to `tabIndex`. Emitted only
    /// for this session; QML moves the whole tab (all panes share a tabIndex).
    void tabPositionRequested(int tabIndex);

    // Daemon pushed a new auto-answer policy for THIS session (a remote client
    // toggled it, or the value delivered on attach). Already applied to the
    // local detector; QML uses this to reflect it in the pane/tab state. NOT a
    // request to send anything back to the daemon.
    void autoAnswerPolicyPushed(bool enabled);
    /// The daemon pushed this session's armed phrase subset (a remote ticked a
    /// phrase, or the stored value arrived on attach). `listVersion` is the
    /// global-list version the selection was made against, carried up to QML
    /// because the authoritative version lives in appSettings.
    void autoAnswerSessionPhrasesPushed(int listVersion, const QStringList &phraseIds);

    void matchFound(int startColumn, int startLine, int endColumn, int endLine);
    void noMatchFound();

    void bellRequest(const QString &message);
    void activity();
    /**
     * Emitted when a DECSCUSR escape sequence requests a cursor shape change.
     * @param shape Cursor shape: 0 = Block, 1 = Underline, 2 = IBeam.
     * @param blinking Whether the cursor should blink.
     */
    void cursorShapeRequest(int shape, bool blinking);

    /**
     * Emitted when DECTCEM (CSI ?25h / ?25l) changes cursor visibility.
     * @param visible True if cursor should be shown, false if hidden.
     */
    void cursorVisibilityRequest(bool visible);

public slots:
    /*! Set named key binding for given widget
     */
    void setKeyBindings(const QString & kb);
    void setTitle(QString name);

    void startShellProgram();

    bool sendSignal(int signal);

    //  Shell program, default is /bin/bash
    void setShellProgram(const QString & progname);

    // Shell program args, default is none
    void setArgs(const QStringList &args);

    int getShellPID();
    void changeDir(const QString & dir);

    // Send some text to terminal
    void sendText(QString text);
    // Send some text to terminal
    void sendKey(int, int, int) const;

    void clearScreen();

    // Search history
    void search(const QString &regexp, int startLine = 0, int startColumn = 0, bool forwards = true );

protected slots:
    void sessionFinished();
    void selectionChanged(bool textSelected);

private slots:
    Konsole::Session* createSession(QString name);
    void onStateChanged(int state);

    // Debounced scan of the emulator's rendered visible grid for a live Claude
    // permission box; on a bare-"Yes" match it injects Enter once per box, when
    // the box has been up for kAutoAnswerFirstMs. Runs on every screen update.
    // In a tab running one of the other AI programs it hands over to
    // runAutoAnswerPromptScan instead; in a remote login (ssh) it does so when
    // no box matched.
    void runAutoAnswerScan();

private:
    // Last value the daemon accepted, and the revision it stamped. The revision
    // is what makes a write conditional rather than last-writer-wins.
    QString  m_note;
    QString  m_windowNote;
    quint32  m_noteRevision = 0;
    quint32  m_windowNoteRevision = 0;
    void _sendNoteMigration();
    void _scheduleNoteMigrationRetry();

    QStringList m_pendingMigrationFrom;
    // Request ids of migrations still unanswered. Exact, so nothing has to infer
    // completion from silence.
    QSet<quint32> m_migrationRequests;
    int      m_migrationAttempts = 0;
    QTimer  *m_migrationRetryTimer = nullptr;
    // Request ids of ordinary note writes still unanswered, so a disconnect can
    // tell the UI exactly which drafts it is holding.
    QSet<quint32> m_noteWriteRequests;
    quint32  m_nextNoteRequestId = 1;
    quint32  _nextNoteRequestId();
    // Returns the request id, or 0 when nothing was sent.
    quint32  _sendNote(quint8 op, bool windowScope, quint32 expectedRev, const QString &text);
    // Whether the daemon has said, on this connection and for this session id,
    // what the note and the window's note are (noteKnown, windowNoteKnown);
    // the request ids of this session's note GETs still unanswered; and the
    // values last announced through noteKnownChanged.
    bool m_noteAnswered = false;
    bool m_windowNoteAnswered = false;
    QSet<quint32> m_noteFetchRequests;
    bool m_noteKnownAnnounced = true;
    bool m_windowNoteKnownAnnounced = true;
    void _forgetNoteAnswers();
    void _announceNoteKnown();

    bool m_attentionFlagged = false;
    /// Last daemon session id we published for, so an IN-PLACE replacement can be
    /// told apart from a reattach to the same session.
    QString m_lastPublishedSessionId;

    //Konsole::KTerminalDisplay *m_terminalDisplay;
    QString _initialWorkingDirectory;
    QString m_shellProgram;
    QStringList m_shellArgs;
    // Declared before m_session: members are set in the order they are declared,
    // and the constructor sets m_session from createSession(), which reads this.
    bool _persistentSession = false;
    Konsole::Session *m_session;

    // --- App-side auto-answer permission-prompt detection + injection (Phase 2) ---
    bool m_autoAnswerEnabled = false;

    /// PER-SESSION set of enabled trigger phrases, by AutoAnswerPhrase::id.
    /// Seeded when the session first needs it from the app-wide list (which
    /// carries each phrase's default), and diverges from then on: toggling a
    /// phrase here affects THIS session only, while adding or removing a phrase
    /// app-wide affects every session because the phrase itself exists or does
    /// not. `m_autoAnswerPhrasesSeeded` distinguishes "not set up yet" from a
    /// deliberately empty set (every phrase switched off), which must not be
    /// re-seeded back to the defaults.
    QSet<QString> m_autoAnswerEnabledPhrases;

    /// Dedupe state for the decline log: the key last declined, and when. The
    /// scan runs on every screen update of the emulator, so a box that sits
    /// declined would otherwise write a record for each (AA_DECLINE_MIN_GAP_MS).
    QString m_aaLastDeclineKey;
    qint64  m_aaLastDeclineMs = 0;
    /// Append one deduped DECLINE record to the auto-answer audit log.
    void aaDeclineLog(const QString &key, const QString &line);
    bool m_autoAnswerPhrasesSeeded = false;

    QTimer *m_autoAnswerDebounce = nullptr;
    QMetaObject::Connection m_autoAnswerConn;   // emulation outputChanged -> scan
    quint32 m_aaLatchHash = 0;                  // per-box one-shot latch key (gates injection)
    bool m_aaLatchActive = false;
    /// Whether the latch above was set by an answer to Claude Code running in this
    /// tab, not over a remote login. Only such a latch is also let go between
    /// scans, by m_autoAnswerBlockConn. Read only while m_aaLatchActive is set.
    bool m_aaLatchLocal = false;
    QMetaObject::Connection m_autoAnswerBlockConn;  // session receivedData -> latch release
    /// The prompt path's one-shot latch: the option lines of the prompt last
    /// answered, as read. Empty while no prompt has been answered.
    QString m_aaLatchSignature;
    /// Whether m_aaLatchSignature was saved by a Claude Code box's answer in a
    /// remote login, rather than by the prompt path's Enter. A box's answer
    /// keeps the prompt path from answering the same prompt again; boxes after
    /// it are told apart by m_aaLatchHash, which reads their command too.
    bool m_aaLatchSignatureFromBox = false;
    /// How many times a scan has looked again because the foreground program
    /// was not yet known to be an AI; see runAutoAnswerScan. Reset by output.
    int m_aaFgRetries = 0;
    /// Since when a Claude Code box not answered yet has been on screen with the
    /// cursor at it, which box (its regionHash), and the timer that looks again
    /// once it has been there for Konsole::kAutoAnswerFirstMs. Not valid while
    /// there is none.
    QElapsedTimer m_aaBoxSeen;
    quint32 m_aaBoxSeenHash = 0;
    QTimer *m_aaFirstTimer = nullptr;
    /// An answer sent as a prompt is drawn can be lost, and the prompt then
    /// waits on a quiet screen with no output to start a scan: after every
    /// answer a scan is started again, and one finding the prompt answered
    /// still waiting on screen, the same, answers it again
    /// (Konsole::kAutoAnswerRecheckFirstMs). The timer that starts it, set while
    /// that scan runs, and how many answers have gone for the prompt latched.
    QTimer *m_aaRecheckTimer = nullptr;
    bool m_aaRecheckDue = false;
    int m_aaSent = 0;
    /// Starts that scan Konsole::autoAnswerRecheckDelayMs(m_aaSent) from now.
    void aaRecheckSoon();
    /// Every key the auto-answer sends, the trust answer's too: when the last
    /// went (m_aaKeyAt) is what sendQuestionKeys() waits out.
    void aaSendKeys(const QString &keys);
    QElapsedTimer m_aaKeyAt;
    /// When the last key of sendQuestionKeys() went, and the timer that scans
    /// once the hold it puts on the auto-answer is over: a box that waited
    /// through it gets no output to start a scan.
    QElapsedTimer m_questionKeysAt;
    QTimer *m_questionKeysTimer = nullptr;

    /// The Trigger Phrases path for the AI programs other than Claude Code:
    /// the question on screen is found as the daemon finds one, and an armed
    /// phrase of `phrases` in it, with the pointer on option 1 reading the
    /// phrase's own answer, is answered with Enter -- once, and again on each
    /// recheck that finds it still there (Konsole::kAutoAnswerPromptTries).
    /// `aiName` goes in the log lines: the program's name, or "remote" in a
    /// remote login, where `phrases` are those of every AI but Claude Code;
    /// there (`remote`) the prompt must also be where the cursor is
    /// (autoAnswerCursorAtPrompt).
    void runAutoAnswerPromptScan(const QVector<Konsole::AutoAnswerPhrase> &phrases,
                                 const QString &aiName, bool remote);
    // The visible rows as a tool reading the tab gets them, joined by newlines;
    // the rows themselves and the cursor's row too when asked for.
    QString aaScreenText(QStringList *rows = nullptr, int *cursorRow = nullptr);

    /// Claude Code's folder-trust question, answered "Yes, I trust this folder"
    /// in this tab while Konsole::setAutoAnswerClaudeTrust is on, whatever
    /// m_autoAnswerEnabled says: a Down, then Return once the look after it
    /// shows the pointer moved. Its own debounce and latch, apart from the
    /// permission prompts'; every decision is Konsole::claudeTrustStep's.
    void runClaudeTrustScan();
    /// Look at the screen for the trust question once output has settled
    /// (m_trustDebounce, then runClaudeTrustScan): on every block of output
    /// while the switch is on.
    void lookForClaudeTrust();
    /// The same, `ms` from now, while the switch is still on.
    void lookForClaudeTrustIn(qint64 ms);
    QTimer *m_trustDebounce = nullptr;
    /// The person's last key in this tab on this Mac (outputFromKeypressEvent),
    /// on the trust answer's monotonic clock (aaTrustClockMs); 0 for none.
    qint64  m_trustTypedMs = 0;
    /// What claudeTrustStep keeps between looks: the box latched, the key
    /// waiting for the look after it, the looks taken again for the foreground.
    Konsole::ClaudeTrustState m_trust;

};

#endif // KSESSION_H
