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

#include "PersistentPty.h"
#include "DaemonClient.h"
#include "Session.h"

#include <QTimer>
#include <QPointer>
#include <QtDebug>
#include <termios.h>

using namespace Konsole;

// Default termios flags matching openpty() defaults.  The daemon applies
// these via tcsetattr(); only VERASE, flow_control, and utf8 vary per call.
static constexpr uint32_t kDefaultIflag = ICRNL | IXON | IXOFF | IMAXBEL;
static constexpr uint32_t kDefaultOflag = OPOST | ONLCR;
static constexpr uint32_t kDefaultCflag = CS8 | CREAD | CLOCAL;
static constexpr uint32_t kDefaultLflag = ISIG | ICANON | ECHO | ECHOE | ECHOK
                                        | ECHOKE | ECHOCTL | IEXTEN;
static constexpr uint16_t kFallbackRows = 24;
static constexpr uint16_t kFallbackCols = 80;

PersistentPty::PersistentPty(QObject *parent)
    : PtyInterface(parent)
{
    // 8 MB byte ring — the same size as the daemon's own ring buffer for
    // each session. This buffer is the raw-byte capture used for
    // .enc save/restore across app launches AND for the response to
    // MSG_REQUEST_SCROLLBACK when a remote client attaches. Capping it at
    // 1 MB silently truncated history saved by Cmd+Q to roughly the last
    // ~10K lines of mostly-printable output (less for graphics-heavy TUI
    // bytes). Bumped to 8 MB to match the daemon's own ring so the save
    // path captures everything the daemon itself was holding. The single
    // PUSH_SCROLLBACK / CREATE_WITH_SCROLLBACK message still fits within
    // MAX_MESSAGE_SIZE (16 MB) with room to spare.
    _scrollbackRing = new RingBuffer(8 * 1024 * 1024);

    connect(DaemonClient::instance(), &DaemonClient::disconnected,
            this, &PersistentPty::_onDaemonDisconnected);
    connect(DaemonClient::instance(), &DaemonClient::reconnected,
            this, &PersistentPty::_onDaemonReconnected);
    connect(DaemonClient::instance(), &DaemonClient::connectionError,
            this, &PersistentPty::_onReconnectFailed);
}

PersistentPty::~PersistentPty()
{
    if (_attached && !_sessionId.isEmpty()) {
        DaemonClient::instance()->sendDetach(_sessionId);
    }
    if (!_sessionId.isEmpty()) {
        DaemonClient::instance()->unregisterSession(_sessionId);
    }
    delete _scrollbackRing;
}

// ---------------------------------------------------------------------------
// PtyInterface overrides — Lifecycle
// ---------------------------------------------------------------------------

int PersistentPty::start(const QString &program, const QStringList &args,
                         const QStringList &env, const QString &workingDir,
                         ulong winid, bool addToUtmp)
{
    Q_UNUSED(winid)
    Q_UNUSED(addToUtmp)

    // Reset state so PersistentPty is reusable after daemon loss or
    // Session::done() auto-restart. The remote-PTY row tracker in particular
    // MUST be cleared here: if the previous session was remote-owned at, say,
    // 40 rows while the local view was 24, leaving _remotePtyRows at 40 would
    // cause Session::effectiveEmulationLines() to grow the restarted shell's
    // emulator to 40 rows until some later local resize refreshes the tracker.
    // The tracker will be reseeded by the next sendResizeAndTrack (triggered
    // below by the fresh MSG_CREATE path) / handleAttachOk / handleSizeChanged,
    // whichever fires first on the new session.
    _sessionExited = false;
    _sessionId.clear();
    _remotePtyRows = 0;
    _remotePtyCols = 0;
    _pendingPostReplaySigwinch = false;
    _awaitingLocalSizeAfterAttach = false;
    _promptSpaceRun = 0;

    // Mac-authoritative scrollback: reset push counters per new session.
    // _pushEpoch starts at 0; the FIRST push we emit (whether triggered by
    // historyAppended or historyRebuilt) self-promotes to a SNAPSHOT and
    // bumps epoch to 1 so the client sees a clean baseline.
    _pushEpoch = 0;
    _pushSequence = 0;
    _outputBytesProcessed = 0;
    _hasEmittedInitialSnapshot = false;
    _snapshotInFlight = false;

    DaemonClient *client = DaemonClient::instance();

    if (!client->isConnected()) {
        if (!client->connectToDaemon()) {
            qWarning() << "PersistentPty::start: failed to connect to daemon";
            return -1;
        }
    }

    uint16_t rows = static_cast<uint16_t>(_windowLines > 0 ? _windowLines : kFallbackRows);
    uint16_t cols = static_cast<uint16_t>(_windowCols > 0 ? _windowCols : kFallbackCols);

    // Background tabs can start before their first real view size arrives.
    // Seed the daemon PTY with a standard terminal size instead of 0x0 so
    // shells do not format the prompt against an invalid geometry.
    if (_windowLines <= 0)
        _windowLines = rows;
    if (_windowCols <= 0)
        _windowCols = cols;

    if (!_pendingScrollback.isEmpty()) {
        // Atomic CREATE with pre-captured scrollback so the daemon ring ends
        // up as [restored bytes][fresh shell output], making the history
        // visible to any remote client that attaches later. _pendingCreatedAt
        // (when non-zero) preserves the session's ORIGINAL creation time so the
        // recreated daemon session reports its true age, not the restore time.
        client->sendCreateWithScrollback(this, program, args, env, workingDir,
                                         rows, cols, _pendingScrollback,
                                         _pendingCreatedAt);
    } else {
        // Normal new session: _pendingCreatedAt is 0 → daemon stamps now.
        client->sendCreate(this, program, args, env, workingDir, rows, cols,
                           _pendingCreatedAt);
    }

    // Spin event loop until handleCreateOk() sets _sessionId, or timeout.
    // 20s (not 5s): right after a daemon RESTART the daemon spends a few seconds
    // on TLS/Bonjour startup before it answers messages. The op is queued in
    // DaemonClient and flushed the instant the socket connects, so we must wait
    // out that startup window rather than give up at 5s and fall back to a local
    // pty (which never registers with the daemon → invisible to remote clients).
    QEventLoop loop;
    _waitLoop = &loop;
    QTimer::singleShot(20000, &loop, &QEventLoop::quit);
    loop.exec();
    _waitLoop = nullptr;

    if (_sessionId.isEmpty()) {
        qWarning() << "PersistentPty::start: CREATE timed out or failed";
        return -1;
    }

    // Drop the staged scrollback now that the daemon has accepted it — we
    // don't want to resend on a future start() (e.g. after daemon reconnect).
    // Same for the staged original creation time: it has been preserved on the
    // recreated session and is now reflected in _createdAt via CREATE_OK.
    _pendingScrollback.clear();
    _pendingCreatedAt = 0;

    _attached = true;
    _sendTermiosIfAttached();
    return 0;
}

void PersistentPty::closePty()
{
    if (_attached && !_sessionId.isEmpty()) {
        DaemonClient::instance()->sendDetach(_sessionId);
    }
    _attached = false;
}

void PersistentPty::requestClose()
{
    if (!_sessionId.isEmpty()) {
        DaemonClient::instance()->sendDestroy(_sessionId);
    }
    _attached = false;
    _sessionExited = true;
}

void PersistentPty::kill()
{
    requestClose();
}

// ---------------------------------------------------------------------------
// PtyInterface overrides — Terminal properties
// ---------------------------------------------------------------------------

void PersistentPty::setWindowSize(int lines, int cols)
{
    const bool sizeChanged = _windowLines != lines || _windowCols != cols;
    const bool completingAttachSizing = _awaitingLocalSizeAfterAttach;

    if (!sizeChanged && !completingAttachSizing)
        return;

    _windowLines = lines;
    _windowCols = cols;
    _awaitingLocalSizeAfterAttach = false;

    // Mac-authoritative PTY size policy: the Mac ALWAYS owns the PTY size and
    // must ALWAYS send its resize, even while a remote client is attached.
    // The daemon honors LOCAL resizes and ignores REMOTE ones, so this is a
    // local resize at the Mac's own size — no duplication risk.
    // (_remoteOwnsSize now means "a remote client is attached", NOT "remote
    // owns the size"; it must no longer suppress the Mac's resize. It still
    // drives the "Remote controlled" overlay via remoteControlChanged.)
    if (_attached && !_sessionId.isEmpty() && !_replaying) {
        sendResizeAndTrack(static_cast<uint16_t>(lines),
                           static_cast<uint16_t>(cols));
        // No emit here — Session::updateTerminalSize calls setWindowSize
        // BEFORE computing the formula (revised ordering), so the tracker
        // update is seen by the subsequent formula evaluation in the same
        // call.
    }
}

void PersistentPty::sendResizeAndTrack(uint16_t rows, uint16_t cols)
{
    // Update the tracker BEFORE sending. Callers that need Session to
    // re-evaluate the formula should emit effectivePtySizeChanged AFTER
    // this returns (the helper itself does NOT emit to avoid re-entry
    // into updateTerminalSize mid-call).
    _remotePtyRows = static_cast<int>(rows);
    _remotePtyCols = static_cast<int>(cols);
    DaemonClient::instance()->sendResize(_sessionId, rows, cols);
}

QSize PersistentPty::windowSize() const
{
    return {_windowCols, _windowLines};
}

void PersistentPty::setFlowControlEnabled(bool on)
{
    _flowControl = on;
    _sendTermiosIfAttached();
}

bool PersistentPty::flowControlEnabled() const
{
    return _flowControl;
}

void PersistentPty::setErase(char erase)
{
    _eraseChar = erase;
    _sendTermiosIfAttached();
}

char PersistentPty::erase() const
{
    return _eraseChar;
}

void PersistentPty::setWriteable(bool writeable)
{
    Q_UNUSED(writeable)
    // No-op: PTY slave is owned by the daemon
}

void PersistentPty::setEmptyPTYProperties()
{
    // No-op: not meaningful for daemon-backed PTY
}

// ---------------------------------------------------------------------------
// PtyInterface overrides — Process info
// ---------------------------------------------------------------------------

qint64 PersistentPty::processId() const
{
    // The daemon owns the shell process — its PID is kept on the daemon
    // side.  The Mac client doesn't need it; foreground process info
    // is derived locally via tcgetpgrp() relayed through MSG_FG_PROCESS_UPDATE.
    return 0;
}

int PersistentPty::foregroundProcessGroup() const
{
    return _fgProcessGroup;
}

bool PersistentPty::isRunning() const
{
    return _attached && !_sessionExited;
}

int PersistentPty::slaveFd() const
{
    return -1;  // PTY slave is owned by the daemon
}

// ---------------------------------------------------------------------------
// PtyInterface overrides — Signal / wait
// ---------------------------------------------------------------------------

bool PersistentPty::sendSignal(int signal)
{
    if (_sessionId.isEmpty())
        return false;

    DaemonClient::instance()->sendSignal(_sessionId, signal);
    return true;
}

bool PersistentPty::waitForFinished(int msecs)
{
    if (_sessionExited)
        return true;

    QEventLoop loop;
    _waitLoop = &loop;
    if (msecs >= 0) {
        QTimer::singleShot(msecs, &loop, &QEventLoop::quit);
    }
    loop.exec();
    _waitLoop = nullptr;

    return _sessionExited;
}

// ---------------------------------------------------------------------------
// PtyInterface overrides — Slots
// ---------------------------------------------------------------------------

void PersistentPty::setUtf8Mode(bool on)
{
    _utf8 = on;
    _sendTermiosIfAttached();
}

void PersistentPty::lockPty(bool lock)
{
    Q_UNUSED(lock)
    // No-op
}

void PersistentPty::sendData(const char *buffer, int length)
{
    // Drop outgoing bytes during scrollback replay. Without this, the local
    // emulator generates replies to queries embedded in the replayed data
    // (e.g. \e[?1;2c for DA1) and those replies end up as fake user input
    // on the fresh shell's command line. See docs/da-response-leak-investigation.md.
    if (_replaying)
        return;

    if (!_attached || _sessionId.isEmpty())
        return;

    DaemonClient::instance()->sendInput(_sessionId, buffer, length);
}

// ---------------------------------------------------------------------------
// Attach to existing daemon session
// ---------------------------------------------------------------------------

int PersistentPty::attachToSession(const QByteArray &sessionId)
{
    DaemonClient *client = DaemonClient::instance();

    if (!client->isConnected()) {
        if (!client->connectToDaemon()) {
            qWarning() << "PersistentPty::attachToSession: failed to connect to daemon";
            return -1;
        }
    }

    _sessionId = sessionId;
    client->registerSession(_sessionId, this);
    client->sendAttach(_sessionId);

    // Spin event loop until handleAttachOk() sets _attached, or timeout.
    // 20s (not 5s) — same reason as start(): survive the daemon's post-restart
    // TLS/Bonjour startup window; the queued op flushes on connect.
    QEventLoop loop;
    _waitLoop = &loop;
    QTimer::singleShot(20000, &loop, &QEventLoop::quit);
    loop.exec();
    _waitLoop = nullptr;

    if (!_attached) {
        qWarning() << "PersistentPty::attachToSession: ATTACH timed out or failed"
                    << sessionId;
        client->unregisterSession(_sessionId);
        _sessionId.clear();
        return -1;
    }

    // Don't send SET_TERMIOS here — the daemon already restored the saved
    // termios from before detach.  Sending default flags would overwrite
    // raw mode set by TUI apps (e.g. Claude CLI, vim).

    // SIGWINCH is deferred to handleReplayEnd() so TUI apps redraw after
    // the scrollback replay is fully processed by the terminal emulator.

    emit sessionIdChanged();
    return 0;
}

// ---------------------------------------------------------------------------
// Daemon disconnect handler
// ---------------------------------------------------------------------------

void PersistentPty::_onDaemonDisconnected()
{
    if (_sessionExited) return;              // Already handled
    if (_waitLoop && _waitLoop->isRunning()) {
        _waitLoop->quit();                   // Inside start()/attach() — let caller handle
        return;
    }
    if (!_attached) return;                  // Not active

    // Clear remote control state so overlay doesn't get stuck
    if (_remoteOwnsSize || !_remoteControllerName.isEmpty()) {
        _remoteOwnsSize = false;
        _remoteControllerName.clear();
        emit remoteControlChanged(false, QString());
    }

    // Save the session ID so we can re-attach after reconnection.
    // Do NOT emit finished() — the daemon session is still alive;
    // the socket just died (e.g. macOS sleep).
    _savedSessionId = _sessionId;
    _daemonDisconnected = true;
    _attached = false;

    // Edge case: socket dropped mid-replay (no MSG_REPLAY_END arrived).
    // Force-clear the replay flag and notify Session so the primary screen's
    // suppressHistoryGrowth flag releases — otherwise live MSG_OUTPUT bytes
    // received after the next reconnect would be silently dropped from
    // history. handleAttachOk() will re-emit replayBegan() on the next
    // attach cycle.
    if (_replaying) {
        _replaying = false;
        emit replayEnded();
    }

    // Unregister from the old socket's session map (it's about to be destroyed)
    if (!_sessionId.isEmpty())
        DaemonClient::instance()->unregisterSession(_sessionId);
}

void PersistentPty::_onDaemonReconnected()
{
    if (!_daemonDisconnected || _savedSessionId.isEmpty())
        return;

    _daemonDisconnected = false;

    // Restore the session ID and re-register before sending ATTACH
    _sessionId = _savedSessionId;
    _savedSessionId.clear();

    DaemonClient *client = DaemonClient::instance();
    client->registerSession(_sessionId, this);
    client->sendAttach(_sessionId);

    // handleAttachOk() will set _attached = true and trigger replay
}

void PersistentPty::_onReconnectFailed(const QString &msg)
{
    if (!_daemonDisconnected)
        return;

    // Reconnection exhausted — now treat it as a real crash
    qWarning() << "PersistentPty: reconnection failed:" << msg
               << "— giving up on session" << _savedSessionId;

    // Clear remote control state so overlay doesn't get stuck
    if (_remoteOwnsSize || !_remoteControllerName.isEmpty()) {
        _remoteOwnsSize = false;
        _remoteControllerName.clear();
        emit remoteControlChanged(false, QString());
    }

    _daemonDisconnected = false;
    _sessionExited = true;
    _savedSessionId.clear();
    _sessionId.clear();

    // Safety net: in the unusual case where _onDaemonDisconnected didn't
    // fire (e.g. straight-to-failed path) but _replaying was still true,
    // ensure Session releases the primary-screen suppression flag.
    if (_replaying) {
        _replaying = false;
        emit replayEnded();
    }

    emit finished(-2, PtyExitStatus::CrashExit);
}

// ---------------------------------------------------------------------------
// Termios sync
// ---------------------------------------------------------------------------

void PersistentPty::_sendTermiosIfAttached()
{
    if (!_attached || _sessionId.isEmpty()) return;
    DaemonClient::instance()->sendSetTermios(
        _sessionId, kDefaultIflag, kDefaultOflag, kDefaultCflag, kDefaultLflag,
        static_cast<uint8_t>(_eraseChar), _flowControl, _utf8);
}

// ---------------------------------------------------------------------------
// Handlers called by DaemonClient
// ---------------------------------------------------------------------------

void PersistentPty::handleCreateOk(const QByteArray &uuid, qint64 createdAt)
{
    _sessionId = uuid;
    _outputSinceAttach = 0;
    if (createdAt > 0)
        _createdAt = createdAt;
    // A new session: no prompt in it yet, whatever the one before had.
    if (!_promptSources.isEmpty()) {
        _promptSources.clear();
        emit promptSourcesChanged();
    }
    DaemonClient::instance()->registerSession(_sessionId, this);
    emit sessionIdChanged();

    if (_waitLoop && _waitLoop->isRunning())
        _waitLoop->quit();
}

void PersistentPty::handleAttachOk(uint16_t rows, uint16_t cols, qint64 createdAt)
{
    _outputSinceAttach = 0;
    _attachedLines = rows;
    _attachedCols = cols;
    // The daemon's list for this session follows, from one that keeps it; drop
    // the one held, which may be another session's.
    if (!_promptSources.isEmpty()) {
        _promptSources.clear();
        emit promptSourcesChanged();
    }
    if (createdAt > 0)
        _createdAt = createdAt;
    // Also seed the remote-PTY tracker. If the session happens to be
    // remote-owned at attach time (we'll learn that from the upcoming
    // MSG_SESSION_CONTROL_STATUS), the formula will pick this value up.
    // Otherwise it remains inert until a subsequent MSG_SIZE_CHANGED.
    _remotePtyRows = rows;
    _remotePtyCols = cols;
    // Clear any stale pending flag from a prior attach cycle.
    _pendingPostReplaySigwinch = false;
    _awaitingLocalSizeAfterAttach = _windowLines <= 0 || _windowCols <= 0;
    if (_awaitingLocalSizeAfterAttach) {
        _windowLines = rows;
        _windowCols = cols;
    }

    if (rows > 0 && cols > 0)
        emit attachSizeAvailable(rows, cols);

    // Republish anything the daemon cannot infer. The daemon retains this
    // session's runtime flags across our disconnect but tags them with the
    // PREVIOUS producer generation, so until we re-report them they are dropped
    // from snapshots and attach replays -- clients would sit at UNKNOWN.
    emit sessionReattached();

    _attached = true;
    _replaying = true;  // REPLAY_DATA messages follow

    // The daemon relays the foreground process only when it changes, so a client
    // attaching to a session whose foreground has not changed since would never
    // learn it. Ask once.
    DaemonClient::instance()->sendFgProcessQuery(_sessionId);

    // Notify Session BEFORE the first MSG_REPLAY_DATA arrives so it can
    // suppress primary-screen HistoryScroll growth for the duration of
    // replay. See Session::onReplayBegan / Emulation::setSuppressPrimaryHistoryGrowth.
    emit replayBegan();

    if (_waitLoop && _waitLoop->isRunning())
        _waitLoop->quit();
}

void PersistentPty::handleReplayData(const uint8_t *data, uint32_t len)
{
    // Replay data goes into the ring so it can be re-saved if the app quits
    // before any new output arrives from the daemon session.
    // CSI scan is intentionally skipped: replay data was already filtered by
    // the daemon before the original capture.
    _scrollbackRing->write(data, len);
    _scrollbackDirty = true;
    emit receivedData(reinterpret_cast<const char *>(data),
                      static_cast<int>(len));
}

void PersistentPty::handleReplayEnd()
{
    _replaying = false;

    if (_awaitingLocalSizeAfterAttach) {
        emit replayEnded();
        return;
    }

    // Defer the post-replay SIGWINCH trigger. We'd like to fire a resize
    // here so the daemon SIGWINCHes the shell and TUI apps redraw, but we
    // CANNOT safely call sendResize yet: the daemon unconditionally makes
    // the local side the size owner on every local MSG_RESIZE, silently
    // stealing size ownership from whichever remote is driving the PTY.
    // The attach queue delivers REPLAY_END BEFORE SESSION_CONTROL_STATUS,
    // so at this exact moment we do not yet know if the session is
    // remote-owned. Instead of guessing from size equality (which has
    // false positives and false negatives), we set a pending flag and
    // handleSessionControlStatus does the actual sendResize ONLY if
    // ownership turns out to be local.
    _pendingPostReplaySigwinch = true;

    // Notify Session so it can reassert cursor visibility in case the
    // replayed bytes ended with \e[?25l and no matching show-cursor.
    emit replayEnded();
}

bool PersistentPty::canClearHistory() const
{
    DaemonClient *client = DaemonClient::instance();
    return !_sessionId.isEmpty() && client->isConnected()
        && (client->negotiatedCapabilities2() & CAP2_CLEAR_HISTORY);
}

bool PersistentPty::clearHistory(const QByteArray &screen)
{
    if (!canClearHistory() || !DaemonClient::instance()->sendClearHistory(_sessionId, _outputSinceAttach, screen))
        return false;
    _scrollbackRing->clear();
    _scrollbackRing->write(reinterpret_cast<const uint8_t *>(screen.constData()), static_cast<size_t>(screen.size()));
    _scrollbackDirty = true;
    return true;
}

void PersistentPty::handleCursorVisibility(bool visible)
{
    emit cursorVisibilityFromDaemon(visible);
}

// Single capture entry point: append the entire chunk into the scrollback
// ring verbatim.
//
// We deliberately do NOT scan for CSI 2J / 3J (clear-screen) here. Reasons:
//   (a) TUI apps (Claude Code, vim, htop, fzf, less, etc.) emit \e[2J
//       continuously for in-place redraws of their viewport. Treating those
//       as "user clears" wipes legitimate scrollback on every keystroke.
//   (b) The ring is bounded (see RingBuffer ctor), so stale bytes rotate
//       out naturally without an explicit clear.
//   (c) On .enc restore via feedScrollback(), any \e[2J in the captured
//       byte stream is just history: the emulator processes everything
//       before it into HistoryScroll first, then \e[2J clears the visible
//       screen, then post-clear bytes render. That is correct VT semantics
//       and matches what the user originally saw.
//
// handleReplayData() also writes straight through (replay bytes were
// already filtered upstream by the daemon).
void PersistentPty::_writeToScrollbackRing(const char *data, int len)
{
    if (len <= 0)
        return;

    _scrollbackRing->write(
        reinterpret_cast<const uint8_t *>(data),
        static_cast<size_t>(len));
    _scrollbackDirty = true;
}

void PersistentPty::handleOutput(const char *data, int len)
{
    // Mac-authoritative scrollback: bump the cumulative output-bytes counter
    // BEFORE any filtering so it tracks what the daemon fanned out, not
    // what we kept locally. Each push stamps this value into the wire-format
    // applies_after_output_seq slot so the client can hold the push until its own
    // bytes-drained counter reaches that mark (drain-before-apply barrier).
    if (len > 0) {
        _outputBytesProcessed += static_cast<uint64_t>(len);
        _outputSinceAttach += static_cast<uint64_t>(len);
    }

    // When a remote client owns the PTY size, the PTY may be wider than
    // the Mac emulator. Shells like zsh send PROMPT_SP: $COLUMNS spaces
    // + \r to detect partial lines. Those excess spaces wrap on the narrower
    // Mac emulator, creating blank lines. Truncate space runs to the Mac's
    // column width to prevent wrapping.
    if (_remoteOwnsSize && _windowCols > 0) {
        QByteArray filtered;
        filtered.reserve(len);
        for (int i = 0; i < len; i++) {
            if (data[i] == ' ') {
                _promptSpaceRun++;
                if (_promptSpaceRun <= _windowCols)
                    filtered.append(data[i]);
                // else: drop excess spaces that would wrap
            } else {
                _promptSpaceRun = 0;
                filtered.append(data[i]);
            }
        }

        _writeToScrollbackRing(filtered.constData(), filtered.size());
        emit receivedData(filtered.constData(), filtered.size());
    } else {
        _writeToScrollbackRing(data, len);
        emit receivedData(data, len);
    }
}

void PersistentPty::handleSessionExited(int exitCode)
{
    _sessionExited = true;
    _attached = false;

    // Always NormalExit: classifying non-zero codes as CrashExit makes
    // Session::done() suppress the tab-close trigger for legitimate `exit N`
    // and signal-killed shells, freezing the tab. _onReconnectFailed() is the
    // only call site that legitimately reports CrashExit (with code -2).
    emit finished(exitCode, PtyExitStatus::NormalExit);

    if (_waitLoop && _waitLoop->isRunning())
        _waitLoop->quit();
}

void PersistentPty::handleDetachOk()
{
    _attached = false;
}

void PersistentPty::handleDestroyOk()
{
    _attached = false;
    _sessionExited = true;
}

void PersistentPty::handleFgProcessUpdate(int pid)
{
    _fgProcessGroup = pid;
}

void PersistentPty::handleFgProcessInfo(int pid, const QString &name,
                                        const QString &cwd)
{
    // The daemon sends empty strings for name and cwd — foreground process info
    // is derived locally on the Mac side via proc_name() and proc_pidinfo(),
    // using the PID relayed through MSG_FG_PROCESS_UPDATE / MSG_FG_PROCESS_INFO.
    Q_UNUSED(name)
    Q_UNUSED(cwd)
    _fgProcessGroup = pid;
}

void PersistentPty::handleError(uint8_t code, const QString &msg)
{
    qWarning() << "PersistentPty: daemon error" << code << msg;

    if (_waitLoop && _waitLoop->isRunning())
        _waitLoop->quit();
}

void PersistentPty::handleSizeChanged(uint16_t rows, uint16_t cols, bool remoteOwns)
{
    // _remoteOwnsSize itself is driven by MSG_SESSION_CONTROL_STATUS, not
    // this message. We only capture the PTY size here so the local Session
    // can compute max(local, remote) for the emulator.
    const bool valueChanged = (_remotePtyRows != rows || _remotePtyCols != cols);
    _remotePtyRows = rows;
    _remotePtyCols = cols;
    Q_UNUSED(remoteOwns)

    if (valueChanged && _remoteOwnsSize)
        emit effectivePtySizeChanged();
}

void PersistentPty::handlePromptSources(bool replace, const QVector<PromptSource> &sources)
{
    if (replace)
        _promptSources = sources;
    else
        _promptSources += sources;
    if (_promptSources.size() > qsizetype(PROMPT_SOURCE_MAX))
        _promptSources.remove(0, _promptSources.size() - qsizetype(PROMPT_SOURCE_MAX));
    emit promptSourcesChanged();
}

void PersistentPty::handleSessionControlStatus(bool remoteOwns, const QString &deviceName,
                                               bool watching)
{
    const bool wasRemoteOwned = _remoteOwnsSize;
    const QString wasControllerName = _remoteControllerName;
    const bool wasWatching = remoteWatching();

    _remoteOwnsSize = remoteOwns;
    _remoteControllerName = remoteOwns ? deviceName : QString();
    _remoteWatching = watching;

    // Emit only when state actually changes. A remote app moving between the
    // foreground and the background changes nothing else, and still has to
    // reach QML: it decides whether this pane badges.
    if (wasRemoteOwned != _remoteOwnsSize || wasControllerName != _remoteControllerName
        || wasWatching != remoteWatching()) {
        emit remoteControlChanged(_remoteOwnsSize, _remoteControllerName);
    }

    // Detach-restore: when the remote client just disconnected, push the
    // Mac's current window size to the daemon. Also updates _remotePtyRows
    // via sendResizeAndTrack.
    if (wasRemoteOwned && !remoteOwns && _attached && !_sessionId.isEmpty()) {
        if (_windowLines > 0 && _windowCols > 0) {
            sendResizeAndTrack(static_cast<uint16_t>(_windowLines),
                               static_cast<uint16_t>(_windowCols));
        }
    }

    // Deferred post-replay SIGWINCH trigger from handleReplayEnd. Fire ONLY
    // if no remote client is currently attached (_remoteOwnsSize now means
    // "a remote is attached"). When a remote is attached we skip this
    // one-shot post-replay resize and let the Mac's normal setWindowSize
    // path drive the SIGWINCH instead — the unconditional
    // effectivePtySizeChanged() emit below still re-evaluates the emulator
    // size. (Historically this gate also kept a local resize from stealing
    // resize ownership, but under the Mac-authoritative policy the daemon
    // ignores remote resizes and a local resize always makes the local side
    // the owner, so there is no ownership left to steal.)
    // In the solo / no-remote case, the resize fires:
    //   - Solo reattach with matching dims → triggers SIGWINCH, TUI redraws
    //   - Solo reattach with STALE daemon dims (view resized during
    //     disconnect) → actually restores the daemon PTY to the Mac's
    //     current dims, and the tracker update via sendResizeAndTrack
    //     makes the unconditional emit below shrink/grow the emulator
    //     correctly.
    //   - Attach to a session the remote just detached from (via the
    //     block above) → the flag may still be pending; the detach-restore
    //     already handled the size, so a second resize is redundant but
    //     harmless (daemon dedups no-op resizes and still fires SIGWINCH).
    if (_pendingPostReplaySigwinch && !_remoteOwnsSize
        && _attached && !_sessionId.isEmpty()
        && _windowLines > 0 && _windowCols > 0) {
        sendResizeAndTrack(static_cast<uint16_t>(_windowLines),
                           static_cast<uint16_t>(_windowCols));
    }
    _pendingPostReplaySigwinch = false;

    // Emit UNCONDITIONALLY — not just on ownership transitions. The daemon
    // sends MSG_SESSION_CONTROL_STATUS to every LOCAL client on attach
    // and on ownership changes, so this handler is
    // the single point where post-attach state stabilization happens. A
    // solo → solo non-transition still needs to drive updateTerminalSize
    // so the formula re-evaluates against whatever sendResizeAndTrack just
    // wrote to _remotePtyRows (e.g. the "solo reattach with stale dims"
    // case). updateTerminalSize is idempotent in the no-op case.
    emit effectivePtySizeChanged();
}

void PersistentPty::restoreSessionControl()
{
    if (_sessionId.isEmpty() || !_attached)
        return;
    DaemonClient::instance()->sendRestoreSessionControl(_sessionId);
}

QByteArray PersistentPty::captureScrollback() const
{
    const uint8_t *p1, *p2;
    size_t len1, len2;
    _scrollbackRing->readAll(&p1, &len1, &p2, &len2);

    // Skip leading UTF-8 continuation bytes at the wrap boundary so consumers
    // (.enc save/restore AND MSG_PUSH_SCROLLBACK forwarding to the daemon) see
    // a valid UTF-8 byte stream from offset 0. Without this, a remote client
    // attach that uses these bytes as the replay payload could render the
    // first multi-byte glyph as a stray U+FFFD replacement character.
    size_t skip = _scrollbackRing->findUtf8Boundary(0);

    QByteArray result;
    const size_t total = len1 + len2;
    if (skip >= total)
        return result;

    result.reserve(static_cast<int>(total - skip));
    if (skip < len1) {
        if (p1 && (len1 - skip) > 0)
            result.append(reinterpret_cast<const char *>(p1 + skip),
                          static_cast<int>(len1 - skip));
        if (p2 && len2)
            result.append(reinterpret_cast<const char *>(p2),
                          static_cast<int>(len2));
    } else {
        const size_t skip2 = skip - len1;
        if (p2 && skip2 < len2)
            result.append(reinterpret_cast<const char *>(p2 + skip2),
                          static_cast<int>(len2 - skip2));
    }
    return result;
}

QByteArray PersistentPty::captureScrollbackStatePayload() const
{
    const auto *session = qobject_cast<const Session *>(parent());
    return session ? session->captureScrollbackStatePayload() : QByteArray();
}

bool PersistentPty::isOnAlternateScreen() const
{
    const auto *session = qobject_cast<const Session *>(parent());
    return session && session->isOnAlternateScreen();
}

QByteArray PersistentPty::captureRenderedScrollback(int maxRows) const
{
    const auto *session = qobject_cast<const Session *>(parent());
    return session ? session->captureRenderedScrollback(maxRows) : QByteArray();
}

void PersistentPty::feedScrollback(const QByteArray &data)
{
    if (data.isEmpty())
        return;
    // Mirror handleReplayData(): write into the ring so a later
    // captureScrollback() includes this restored history, preventing
    // subsequent save cycles from overwriting the .enc file with only
    // post-restart output.
    _scrollbackRing->write(
        reinterpret_cast<const uint8_t *>(data.constData()),
        static_cast<size_t>(data.size()));
    _scrollbackDirty = true;
}

void PersistentPty::handleFontDataRequest(const QString &fontName)
{
    emit fontDataRequested(fontName);
}

// ---------------------------------------------------------------------------
// Mac-authoritative scrollback push pipeline
// ---------------------------------------------------------------------------

bool PersistentPty::_emitSnapshotPush()
{
    if (_sessionId.isEmpty())
        return false;
    DaemonClient *client = DaemonClient::instance();
    if (!client->isConnected())
        return false;
    if (!(client->negotiatedCapabilities() & CAP_AUTHORITATIVE_SCROLLBACK))
        return false;

    // SNAPSHOT body is the FULL HistoryScroll (capped at the captureRendered
    // ceiling). An empty body is normally a VALID snapshot -- it tells the client
    // "scrollback is empty under the new epoch", which is what a user-issued
    // clear (CSI 3J) must produce.
    QByteArray body = captureRenderedScrollback();

    // DO NOT suppress the push here. Every caller gates the paired active-screen
    // SEED on this function returning true:
    //
    //     if (_emitSnapshotPush()) { ... sendActiveScreenSeed(...) }
    //
    // so any `return false` also withholds the SEED -- and with no seed the remote
    // has NO screen content at all: a blank terminal showing only a cursor, and a
    // client that appears to hang while loading. Two guards lived here (skip an
    // empty capture on the alternate screen; skip a degenerate zero-column
    // capture). Both aimed at stopping a zero-row SNAPSHOT from wiping good
    // scrollback, and both traded a cosmetic wipe for an unusable terminal.
    //
    // To reinstate empty-snapshot suppression, the SEED must be decoupled from the
    // snapshot result first: a suppressed push still has to deliver the seed, and
    // the epoch/sequence the seed carries must stay consistent with what the
    // client last accepted.

    // Bump epoch BEFORE sequence so the first push within a new epoch
    // carries (epoch=N, sequence=1). The client rejects (currentEpoch+1, seq != 1)
    // since deltas always require seq == lastSeq + 1 within an epoch.
    ++_pushEpoch;
    _pushSequence = 1;

    client->sendAuthoritativeScrollbackPush(_sessionId,
                                            RENDERED_PUSH_KIND_SNAPSHOT,
                                            _pushEpoch,
                                            _pushSequence,
                                            _outputBytesProcessed,
                                            body);
    _hasEmittedInitialSnapshot = true;
    _snapshotInFlight = true;
    // Drain the in-flight gate on the next event loop turn so a continuous
    // resize-drag doesn't busy-loop snapshots back-to-back inside the
    // current event handler. Coarse but effective; the user-visible result
    // is one snapshot per Qt event-loop iteration during a drag, which
    // amortizes nicely against actual resize event throttling.
    QTimer::singleShot(0, this, [this]() { _snapshotInFlight = false; });
    return true;
}

bool PersistentPty::_emitDeltaAppendPush(int rowCount)
{
    if (rowCount <= 0)
        return false;
    if (_sessionId.isEmpty())
        return false;
    DaemonClient *client = DaemonClient::instance();
    if (!client->isConnected())
        return false;
    if (!(client->negotiatedCapabilities() & CAP_AUTHORITATIVE_SCROLLBACK))
        return false;

    const auto *session = qobject_cast<const Session *>(parent());
    if (!session)
        return false;
    QByteArray body = session->captureAppendedRows(rowCount);
    if (body.isEmpty())
        return false;

    // Detect byte-budget clipping inside captureRenderedScrollback. The body
    // starts with [4B row_count][2B cols]; if the encoded row_count is less
    // than the rowCount we asked for, the budget pre-walk dropped oldest
    // rows. Sending the clipped body as a DELTA_APPEND with the next
    // sequence number would silently lose rows — the client reads the embedded
    // row_count and consumes that many, then expects seq+1 to start with
    // the NEXT rows, but those dropped rows are gone forever. Demote to
    // SNAPSHOT instead so the client replaces its scrollback with what we have
    // and the epoch resets, restoring invariants.
    if (body.size() < 4) {
        // Malformed — bail to SNAPSHOT.
        return false;
    }
    const uint32_t encodedRowCount =
        static_cast<uint8_t>(body[0])        |
        (static_cast<uint8_t>(body[1]) << 8) |
        (static_cast<uint8_t>(body[2]) << 16)|
        (static_cast<uint8_t>(body[3]) << 24);
    if (encodedRowCount < static_cast<uint32_t>(rowCount)) {
        // Clipped — let the caller (onSessionHistoryAppended) fall through
        // to the SNAPSHOT path.
        return false;
    }

    ++_pushSequence;
    client->sendAuthoritativeScrollbackPush(_sessionId,
                                            RENDERED_PUSH_KIND_DELTA_APPEND,
                                            _pushEpoch,
                                            _pushSequence,
                                            _outputBytesProcessed,
                                            body);
    return true;
}

void PersistentPty::onSessionHistoryAppended(int rowsAdded, int totalLines)
{
    Q_UNUSED(totalLines);
    if (rowsAdded <= 0)
        return;
    // No initial snapshot yet (e.g. no remote attached when the first
    // historyAppended fires) — skip. Once a remote attaches, the daemon
    // pulls the full scrollback via the existing initial-attach path
    // (MSG_REQUEST_SCROLLBACK → MSG_PUSH_SCROLLBACK) which is independent
    // of this pipeline; subsequent steady-state growth will then go
    // through here. The client treats every resync request the same: snapshot
    // first, deltas after.
    //
    // Once we HAVE emitted at least one snapshot, deltas are valid
    // immediately — the client keys off epoch/sequence.
    if (!_hasEmittedInitialSnapshot) {
        if (_emitSnapshotPush()) {
            const auto *session = qobject_cast<const Session *>(parent());
            if (session)
                DaemonClient::instance()->sendActiveScreenSeed(
                    session->captureActiveScreenSeed(_pushEpoch,
                                                     _pushSequence,
                                                     _outputBytesProcessed,
                                                     /*blankRemoteOnlyRows=*/true));
        }
        return;
    }
    if (!_emitDeltaAppendPush(rowsAdded)) {
        // Capture failed (empty / disconnected / cap missing). Try to
        // promote to SNAPSHOT so the client doesn't drift; if THAT also fails
        // there's nothing we can do — the client will request a resync the next
        // time it observes a sequence gap.
        if (_emitSnapshotPush()) {
            const auto *session = qobject_cast<const Session *>(parent());
            if (session)
                DaemonClient::instance()->sendActiveScreenSeed(
                    session->captureActiveScreenSeed(_pushEpoch,
                                                     _pushSequence,
                                                     _outputBytesProcessed,
                                                     /*blankRemoteOnlyRows=*/true));
        }
    }
}

void PersistentPty::onSessionHistoryRebuilt()
{
    // Resize-drag throttle: while a snapshot is in flight (within the
    // current Qt event-loop turn), drop intermediate rebuild events. The
    // last historyRebuilt() before the gate clears wins — a continuous
    // drag emits hundreds of resize events; we ship at most one snapshot
    // per event-loop turn while the client catches up.
    if (_snapshotInFlight)
        return;
    if (_emitSnapshotPush()) {
        // Defer the active-screen seed capture to the next Qt event-loop
        // turn (QTimer::singleShot(0, ...)). historyRebuilt fires
        // SYNCHRONOUSLY mid-parse from inside Vt102Emulation::receiveData
        // when ESC[3J is processed. At that moment, the Screen has been
        // erased by the preceding ESC[2J but the new shell prompt that
        // follows in the same byte chunk has NOT been rendered yet.
        // Capturing now would ship a "blank screen" seed; deferring lets
        // receiveData() finish processing the prompt bytes first so the
        // seed reflects post-prompt state.
        const QPointer<PersistentPty> self(this);
        const quint64 epoch = _pushEpoch;
        const quint64 seq = _pushSequence;
        const quint64 outputSeq = _outputBytesProcessed;
        QTimer::singleShot(0, this, [self, epoch, seq, outputSeq]() {
            if (!self) return;
            const auto *session = qobject_cast<const Session *>(self->parent());
            if (!session) return;
            DaemonClient::instance()->sendActiveScreenSeed(
                session->captureActiveScreenSeed(epoch,
                                                 seq,
                                                 outputSeq,
                                                 /*blankRemoteOnlyRows=*/true));
        });
    }
}

void PersistentPty::requestSnapshotResyncFromRemote(bool blankRemoteOnlyRows)
{
    // Explicit resync request from a remote client via the daemon. Bypass the
    // snapshot-in-flight throttle: this is reactive, not a resize burst,
    // and the remote will keep showing stale scrollback until the SNAPSHOT
    // arrives. _emitSnapshotPush() still self-arms _snapshotInFlight on
    // success so any concurrent rebuild storm collapses around this push.
    _snapshotInFlight = false;
    if (_emitSnapshotPush()) {
        // Defer the active-screen capture until DaemonClient has processed any
        // MSG_OUTPUT messages already queued behind MSG_REQUEST_SCROLLBACK.
        // A fresh shell prompt can sit in that same read buffer on new-tab
        // attach; capturing immediately would ship a blank seed that can
        // overwrite the prompt on a remote client.
        const QPointer<PersistentPty> self(this);
        const quint64 epoch = _pushEpoch;
        const quint64 seq = _pushSequence;
        QTimer::singleShot(0, this, [self, epoch, seq, blankRemoteOnlyRows]() {
            if (!self) return;
            const auto *session = qobject_cast<const Session *>(self->parent());
            if (!session) return;
            DaemonClient::instance()->sendActiveScreenSeed(
                session->captureActiveScreenSeed(epoch,
                                                 seq,
                                                 self->_outputBytesProcessed,
                                                 blankRemoteOnlyRows));
        });
    }
}
