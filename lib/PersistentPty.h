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

#ifndef PERSISTENTPTY_H
#define PERSISTENTPTY_H

#include "PtyInterface.h"
#include "PromptSourceTags.h"
#include "ring_buffer.h"
#include <QByteArray>
#include <QEventLoop>

namespace Konsole {

class DaemonClient;  // forward decl

class PersistentPty : public PtyInterface {
    Q_OBJECT
public:
    explicit PersistentPty(QObject *parent = nullptr);
    ~PersistentPty() override;

    // PtyInterface overrides
    int start(const QString &program, const QStringList &args,
              const QStringList &env, const QString &workingDir,
              ulong winid, bool addToUtmp) override;
    void closePty() override;       // DETACH
    void requestClose() override;   // DESTROY
    void kill() override;           // DESTROY (fire-and-forget)
    void setWindowSize(int lines, int cols) override;
    QSize windowSize() const override;
    void setFlowControlEnabled(bool on) override;
    bool flowControlEnabled() const override;
    void setErase(char erase) override;
    char erase() const override;
    void setWriteable(bool writeable) override;
    void setEmptyPTYProperties() override;
    qint64 processId() const override;
    int foregroundProcessGroup() const override;
    bool isRunning() const override;
    int slaveFd() const override;
    bool sendSignal(int signal) override;
    bool waitForFinished(int msecs = -1) override;

    void setUtf8Mode(bool on) override;
    void lockPty(bool lock) override;
    void sendData(const char *buffer, int length) override;

    // Attach to existing daemon session
    int attachToSession(const QByteArray &sessionId);
    QByteArray sessionId() const { return _sessionId; }
    QSize attachedWindowSize() const { return {_attachedCols, _attachedLines}; }

    // Daemon-reported creation time (UNIX seconds) for this live session.
    // Seeded from CREATE_OK / ATTACH_OK; 0 until the session is established.
    // Persisted by the app so a restored session keeps its ORIGINAL age.
    qint64 createdAt() const { return _createdAt; }

    // Called by DaemonClient. createdAt is the daemon-reported creation time
    // (UNIX seconds) trailing the OK reply; 0 from older daemons.
    void handleCreateOk(const QByteArray &uuid, qint64 createdAt = 0);
    void handleAttachOk(uint16_t rows, uint16_t cols, qint64 createdAt = 0);
    void handleReplayData(const uint8_t *data, uint32_t len);
    void handleReplayEnd();
    void handleOutput(const char *data, int len);
    void handleSessionExited(int exitCode);
    void handleDetachOk();
    void handleDestroyOk();
    void handleFgProcessUpdate(int pid);
    void handleFgProcessInfo(int pid, const QString &name, const QString &cwd);
    void handleError(uint8_t code, const QString &msg);
    void handleSizeChanged(uint16_t rows, uint16_t cols, bool remoteOwns);
    void handleSessionControlStatus(bool remoteOwns, const QString &deviceName, bool watching);
    void handleFontDataRequest(const QString &fontName);
    void handleCursorVisibility(bool visible);
    // MSG_PROMPT_SOURCE: `replace` (PROMPT_SOURCE_LIST) the session's whole
    // list, else one more prompt after those.
    void handlePromptSources(bool replace, const QVector<PromptSource> &sources);

    /// Who typed the prompts Claude Code was given in this session, oldest
    /// first, as the daemon keeps them. Empty from a daemon that does not say.
    const QVector<PromptSource> &promptSources() const { return _promptSources; }

    bool remoteOwnsSize() const { return _remoteOwnsSize; }
    /// An attached remote client has its app in the FOREGROUND, so the session's
    /// output is on someone's screen. Never true without an attached remote.
    bool remoteWatching() const { return _remoteOwnsSize && _remoteWatching; }
    QString remoteControllerName() const { return _remoteControllerName; }

    // Returns the most recently observed daemon PTY row count. Sources:
    // handleAttachOk (seeded from ATTACH_OK), handleSizeChanged (remote-driven
    // broadcasts), and sendResizeAndTrack (local-driven sendResize). Used by
    // Session::effectiveEmulationLines() to compute max(local, remote) rows.
    int remotePtyRows() const { return _remotePtyRows; }

    // True while the local view has never reported a size. Used by the
    // attachSizeAvailable lambda in Session to decide whether to use
    // ATTACH_OK dims directly (bootstrap) or to preserve local cols.
    bool isAwaitingLocalSizeAfterAttach() const { return _awaitingLocalSizeAfterAttach; }

    void restoreSessionControl();

    QByteArray captureScrollback() const;
    QByteArray captureScrollbackStatePayload() const;
    // Cell-based rendered scrollback (MSG_PUSH_SCROLLBACK, PUSH_SCROLLBACK_RENDERED).
    // Returns an already-serialized payload (without the leading session_id),
    // capped to the most recent @p maxRows history rows.
    bool isOnAlternateScreen() const;
    QByteArray captureRenderedScrollback(int maxRows = kDefaultRenderedScrollbackRows) const;
    void feedScrollback(const QByteArray &data);
    bool scrollbackDirty() const { return _scrollbackDirty; }
    void clearScrollbackDirty() { _scrollbackDirty = false; }
    // Clear History: whether the daemon can clear its copy of this session's
    // history now; and that done, this side's copy (the byte ring) holding
    // only @p screen, the bytes that draw the screen. False, changing
    // nothing, when it cannot.
    bool canClearHistory() const;
    bool clearHistory(const QByteArray &screen);

    // Mac-authoritative scrollback push pipeline. Slots wired to
    // Session::historyAppended / historyRebuilt by Session::_connectPtySignals.
    //
    //   onSessionHistoryAppended  — emits a DELTA_APPEND push containing only
    //                                the @p rowsAdded most recent HistoryScroll
    //                                rows. Demoted to a SNAPSHOT if the
    //                                serialized delta would bust the 14 MB
    //                                byte budget or if the session hasn't
    //                                emitted an initial snapshot yet.
    //   onSessionHistoryRebuilt   — emits a SNAPSHOT push with the full
    //                                HistoryScroll, increments _pushEpoch and
    //                                resets _pushSequence.
    //
    // Both are no-ops if the session isn't yet attached to the daemon, or if
    // the daemon/socket isn't connected. Nothing is queued for later — the
    // client will resync on the next event that produces a push.
    void onSessionHistoryAppended(int rowsAdded, int totalLines);
    void onSessionHistoryRebuilt();

    // Called by DaemonClient when it receives MSG_REQUEST_SNAPSHOT_RESYNC
    // from the daemon (i.e. a remote client lost the delta-append epoch/sequence
    // chain and needs a fresh baseline). Issues a SNAPSHOT push immediately
    // — bumping epoch and resetting sequence — bypassing the snapshot-in-
    // flight throttle since this is an explicit catch-up request rather
    // than a passive resize-burst signal.
    void requestSnapshotResyncFromRemote(bool blankRemoteOnlyRows = false);

    // Toggle the replay flag around file-based scrollback replay so the
    // emulator's DA/DSR/etc. replies generated while digesting the replayed
    // bytes are dropped in sendData() instead of leaking onto the fresh
    // shell's stdin. See docs/da-response-leak-investigation.md.
    void beginScrollbackReplay() { _replaying = true; }
    void endScrollbackReplay()   { _replaying = false; }
    bool isReplaying() const     { return _replaying; }

    // Stash restored-scrollback bytes so the next start() call uses
    // MSG_CREATE_WITH_SCROLLBACK instead of MSG_CREATE. The daemon will
    // pre-fill its ring before polling the PTY, so remote clients that
    // later attach see the restored history via send_replay().
    void setPendingScrollback(const QByteArray &data) { _pendingScrollback = data; }

    // Stash the ORIGINAL creation time (UNIX seconds) so the next start() that
    // takes the CREATE_WITH_SCROLLBACK path tells the daemon to preserve it on
    // the recreated session, instead of stamping the restore moment. Only used
    // on the restore-recreate path; normal new sessions leave this 0 and the
    // daemon stamps time(nullptr).
    void setPendingCreatedAt(qint64 createdAt) { _pendingCreatedAt = createdAt; }

signals:
    void attachSizeAvailable(int rows, int cols);
    void sessionIdChanged();
    /// Emitted on EVERY successful attach, including the ASYNC reconnect path.
    /// sessionIdChanged() does NOT cover that path -- it belongs to the
    /// synchronous attachToSession() -- so anything that must be republished
    /// after the socket comes back has to listen here instead.
    void sessionReattached();
    void fontDataRequested(const QString &fontName);
    void remoteControlChanged(bool remoteOwns, const QString &deviceName);
    void promptSourcesChanged();
    // Emitted whenever the effective PTY size tracker (_remotePtyRows) may
    // have changed in a way that matters for Session::updateTerminalSize.
    // Sources: handleSizeChanged under the _remoteOwnsSize gate, and
    // handleSessionControlStatus unconditionally.
    void effectivePtySizeChanged();
    // Emitted right after MSG_ATTACH_OK arrives, BEFORE any MSG_REPLAY_DATA
    // chunks are forwarded to the emulator. Session uses this to set the
    // primary Screen's suppressHistoryGrowth flag so the daemon's byte ring
    // (which carries interleaved \\e[?1049h/\\e[?1049l from TUI cycles)
    // doesn't deposit alt-screen content into primary HistoryScroll while
    // it replays through the VT parser.
    void replayBegan();
    // Emitted after the daemon finishes sending MSG_REPLAY_DATA chunks so
    // Session can reassert cursor visibility (see Session::forceShowCursor).
    void replayEnded();
    // Emitted when the daemon sends MSG_CURSOR_VISIBILITY out-of-band after
    // replay, so Session can correct the emulator's DECTCEM state.
    void cursorVisibilityFromDaemon(bool visible);

private slots:
    void _onDaemonDisconnected();
    void _onDaemonReconnected();
    void _onReconnectFailed(const QString &msg);

private:
    void _sendTermiosIfAttached();
    void _writeToScrollbackRing(const char *data, int len);

    // Send a resize to the daemon AND update the local _remotePtyRows/Cols
    // tracker. The daemon does not send its MSG_SIZE_CHANGED broadcast back
    // to the client whose resize caused it, so handleSizeChanged won't
    // refresh the tracker after our own send. Use this helper at
    // every direct sendResize call site to keep the tracker accurate.
    // Pre-condition: _attached && !_sessionId.isEmpty().
    void sendResizeAndTrack(uint16_t rows, uint16_t cols);

    // Mac-authoritative scrollback push state. Maintained per PersistentPty
    // (i.e. per session). _pushEpoch is bumped on every SNAPSHOT we send;
    // _pushSequence is bumped on every push (snapshot or delta) within an
    // epoch. Clients use these to detect drops/reorders and request resync.
    //
    // _outputBytesProcessed is the cumulative MSG_OUTPUT byte count digested
    // by handleOutput() for this session. Stamped into each push as
    // "applies_after_output_seq" so the client holds the push until its own
    // bytes-drained counter reaches that mark (drain-before-apply barrier).
    //
    // _hasEmittedInitialSnapshot is false until the first push is sent. We
    // promote any DELTA_APPEND fired before that to a SNAPSHOT so the client sees
    // an authoritative baseline before any deltas land.
    //
    // _snapshotInFlight is the resize-throttle gate: while true, additional
    // historyRebuilt() emissions are suppressed (intermediates dropped). It
    // clears on a single-shot Qt::QueuedConnection callback to drain the
    // event loop once between snapshots — a coarse-grained "one snapshot
    // per Qt event-loop turn" budget. Good enough for resize-drag bursts;
    // tighten to a real RTT-tracked window only if we ever see clients
    // overwhelmed in practice.
    uint64_t _pushEpoch = 0;
    uint64_t _pushSequence = 0;
    uint64_t _outputBytesProcessed = 0;
    // The MSG_OUTPUT bytes drawn since CREATE_OK or ATTACH_OK, as the daemon
    // counts them, for clearHistory(): those it sent after them it keeps.
    uint64_t _outputSinceAttach = 0;
    bool _hasEmittedInitialSnapshot = false;
    bool _snapshotInFlight = false;
    // Internal helper used by both onSessionHistoryRebuilt() and the demote
    // path inside onSessionHistoryAppended(). Sends a SNAPSHOT push covering
    // the entire current HistoryScroll, bumping _pushEpoch and resetting
    // _pushSequence. Returns false on failure (not connected, no UUID,
    // capture empty). On success, sets _hasEmittedInitialSnapshot=true and
    // arms the snapshot-in-flight gate.
    bool _emitSnapshotPush();
    // Internal helper used by onSessionHistoryAppended() after the snapshot
    // gate is open. Sends a DELTA_APPEND covering the last @p rowCount rows.
    // Returns false if the capture was empty or undersized — caller should
    // demote to SNAPSHOT.
    bool _emitDeltaAppendPush(int rowCount);

    QByteArray _sessionId;
    QByteArray _savedSessionId;  // Preserved across daemon disconnect for re-attach
    qint64 _createdAt = 0;       // Daemon-reported creation time (UNIX seconds)
    int _windowLines = 0, _windowCols = 0;
    int _attachedLines = 0, _attachedCols = 0;  // PTY size reported by daemon on ATTACH_OK
    // Most-recently observed daemon PTY size. Seeded on attach, updated on
    // remote-driven broadcasts and local-driven sendResizeAndTrack. Read by
    // Session::effectiveEmulationLines() to compute max(local, remote) rows.
    int _remotePtyRows = 0;
    int _remotePtyCols = 0;  // captured for diagnostics; not used by the fix
    // Set by handleReplayEnd to request a post-replay SIGWINCH trigger.
    // handleSessionControlStatus processes it once ownership is known,
    // firing the resize only if the session is NOT remote-owned. This keeps
    // a local resize, which the daemon always takes as making the local side
    // the size owner, from stealing ownership on attach to remote-owned
    // sessions.
    bool _pendingPostReplaySigwinch = false;
    bool _attached = false;
    bool _sessionExited = false;
    bool _daemonDisconnected = false;  // Daemon lost, waiting for reconnect
    int _fgProcessGroup = 0;
    bool _flowControl = true;
    char _eraseChar = 0;
    bool _utf8 = true;
    bool _replaying = false;
    bool _awaitingLocalSizeAfterAttach = false;  // Attached before the visible view reported its real size
    bool _remoteOwnsSize = false;  // True while a remote client owns the PTY size
    QString _remoteControllerName;  // Device name of the remote controller
    bool _remoteWatching = false;  // Last remote_watching reported; read through remoteWatching()
    QVector<PromptSource> _promptSources;  // see promptSources()
    int _promptSpaceRun = 0;       // Tracks consecutive spaces for PROMPT_SP filtering
    QEventLoop *_waitLoop = nullptr;  // For synchronous start()/waitForFinished()
    RingBuffer *_scrollbackRing;  // 8 MB client-side capture (matches daemon ring)
    bool _scrollbackDirty = false;
    // Restored scrollback bytes staged by Session::feedScrollback(), consumed
    // by the next start() call to send MSG_CREATE_WITH_SCROLLBACK. Cleared on
    // successful CREATE so we don't resend on subsequent restarts.
    QByteArray _pendingScrollback;
    // Original creation time (UNIX seconds) staged by Session::feedScrollback()
    // via setPendingCreatedAt(), consumed by the next start() so the
    // MSG_CREATE_WITH_SCROLLBACK preserves it on the recreated daemon session.
    // Cleared (with _pendingScrollback) on successful CREATE.
    qint64 _pendingCreatedAt = 0;
};

} // namespace Konsole

#endif // PERSISTENTPTY_H
