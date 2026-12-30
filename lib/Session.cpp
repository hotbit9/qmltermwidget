/*
    This file is part of Konsole

    Copyright (C) 2006-2007 by Robert Knight <robertknight@gmail.com>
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

// Own
#include "Session.h"
#include <QDateTime>

// Standard
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

#include "Screen.h"
#include "konsole_wcwidth.h"

// Qt
#include <QApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QStringList>
#include <QTextStream>
#include <QtDebug>
#include <QRegularExpression>

#include "TerminalCharacterDecoder.h"

#include "Pty.h"
#include "PersistentPty.h"
#include "DaemonClient.h"
#include "local_protocol.h"
#include "ScreenWindow.h"
//#include "kptyprocess.h"
#include "TerminalDisplay.h"
#include "ShellCommand.h"
#include "Vt102Emulation.h"

// QMLTermWidget
#include <QQuickWindow>

using namespace Konsole;
using namespace Qt::Literals::StringLiterals;

// zsh reads its startup files from ZDOTDIR. Pointed at the app's
// shell-integration folder (Contents/Resources/shell-integration), zsh runs
// that folder's .zshenv first, which puts the user's own ZDOTDIR back
// (CRT_USER_ZDOTDIR, absent when they had none), and once their rc files
// have run puts the folder's `open` first on the PATH, so a web page a
// program opens can show in the app. BROWSER names the same `open` unless
// the user set one. `inheritsAppEnv`: the shell also gets the app's own
// environment (a local Pty does; a daemon session gets env alone).
static void addShellIntegration(QStringList &env, const QString &exec, bool inheritsAppEnv)
{
    if (QFileInfo(exec).fileName() != QLatin1String("zsh"))
        return;
    const QString dir = QDir(QCoreApplication::applicationDirPath()
                             + QLatin1String("/../Resources/shell-integration")).canonicalPath();
    if (dir.isEmpty() || !QFileInfo(dir + QLatin1String("/zsh/.zshenv")).isFile())
        return;
    const QString zdotdir = dir + QLatin1String("/zsh");

    // The value `name` would have in the shell, as the last entry of env
    // naming it, else the app's own when the shell inherits it.
    auto valueOf = [&](const char *name, QString *value) {
        const QString prefix = QLatin1String(name) + QLatin1Char('=');
        for (int i = env.size() - 1; i >= 0; --i) {
            if (env.at(i).startsWith(prefix)) {
                *value = env.at(i).mid(prefix.size());
                return true;
            }
        }
        if (inheritsAppEnv && qEnvironmentVariableIsSet(name)) {
            *value = qEnvironmentVariable(name);
            return true;
        }
        return false;
    };

    QString userZdotdir;
    const bool hasZdotdir = valueOf("ZDOTDIR", &userZdotdir) && userZdotdir != zdotdir;
    QString browser;
    const bool hasBrowser = valueOf("BROWSER", &browser);
    env.removeIf([](const QString &e) {
        return e.startsWith(QLatin1String("ZDOTDIR=")) || e.startsWith(QLatin1String("CRT_USER_ZDOTDIR="));
    });
    env << QLatin1String("ZDOTDIR=") + zdotdir;
    if (hasZdotdir)
        env << QLatin1String("CRT_USER_ZDOTDIR=") + userZdotdir;
    // Many programs split BROWSER at spaces, and the app's folder may have
    // one ("CRT Plus.app"): then the bare name, which the PATH finds.
    if (!hasBrowser) {
        const QString shim = dir + QLatin1String("/bin/open");
        env << QLatin1String("BROWSER=") + (shim.contains(QLatin1Char(' ')) ? QStringLiteral("open") : shim);
    }
}

namespace {
bool isInteractiveShellProcess(const QString &name)
{
    static const QStringList shellNames = {
        QStringLiteral("bash"),
        QStringLiteral("zsh"),
        QStringLiteral("fish"),
        QStringLiteral("sh"),
        QStringLiteral("dash"),
        QStringLiteral("ksh"),
        QStringLiteral("csh"),
        QStringLiteral("tcsh"),
        QStringLiteral("ash"),
        QStringLiteral("nu"),
        QStringLiteral("xonsh"),
        QStringLiteral("pwsh"),
        QStringLiteral("login")
    };

    return shellNames.contains(name, Qt::CaseInsensitive);
}
} // namespace

int Session::lastSessionId = 0;

Session::Session(bool usePersistentPty, QObject* parent) :
    QObject(parent),
        _shellProcess(nullptr)
        , _emulation(nullptr)
        , _monitorActivity(false)
        , _monitorSilence(false)
        , _notifiedActivity(false)
        , _autoClose(true)
        , _wantedClose(false)
        , _silenceSeconds(10)
        , _isTitleChanged(false)
        , _addToUtmp(false)
        , _flowControl(true)
        , _fullScripting(false)
        , _sessionId(0)
//   , _zmodemBusy(false)
//   , _zmodemProc(0)
//   , _zmodemProgress(0)
        , _hasDarkBackground(false)
        , _foregroundProcessInfo(NULL)
        , _foregroundPid(0)
        , _usePersistentPty(usePersistentPty)
        , _waitingForPrompt(false)
        , _scrollPendingCount(0)
        , _hasEstablishedTerminalSize(false)
        , _shouldSnapViewsOnInitialSizeEstablish(false)
        , _remoteInflatedEmulationActive(false)
        , _lastKnownForegroundProcessName()
        , _lastKnownForegroundWasInteractiveShell(false)
{
    _sessionId = ++lastSessionId;

    //create teletype for I/O with shell process
    if (_usePersistentPty) {
        _shellProcess = new PersistentPty(this);
    } else {
        _shellProcess = new Pty();
    }
    ptySlaveFd = _shellProcess->slaveFd();

    //create emulation backend
    _emulation = new Vt102Emulation();

    connect( _emulation, SIGNAL( titleChanged( int, const QString & ) ),
             this, SLOT( setUserTitle( int, const QString & ) ) );
    connect( _emulation, SIGNAL( stateSet(int) ),
             this, SLOT( activityStateSet(int) ) );
//    connect( _emulation, SIGNAL( zmodemDetected() ), this ,
//            SLOT( fireZModemDetected() ) );
    connect( _emulation, SIGNAL( changeTabTextColorRequest( int ) ),
             this, SIGNAL( changeTabTextColorRequest( int ) ) );
    connect( _emulation, SIGNAL(profileChangeCommandReceived(const QString &)),
             this, SIGNAL( profileChangeCommandReceived(const QString &)) );

    connect(_emulation, SIGNAL(imageResizeRequest(QSize)),
            this, SLOT(onEmulationSizeChange(QSize)));
    connect(_emulation, SIGNAL(imageSizeChanged(int, int)),
            this, SLOT(onViewSizeChange(int, int)));
    connect(_emulation, &Vt102Emulation::cursorChanged,
            this, &Session::cursorChanged);
    connect(_emulation, &Vt102Emulation::cursorVisibilityChanged,
            this, &Session::cursorVisibilityChanged);

    // Mac-authoritative scrollback: relay history mutation observers from
    // Emulation up to our own signals so PersistentPty (and beyond, the
    // daemon → remote-client fanout) can forward authoritative pushes.
    // Both are direct connections — emit during the originating call so
    // the push prefix's applies_after_output_seq mark stays in sync with
    // the bytes the daemon has already fanned out.
    connect(_emulation, &Emulation::historyAppended,
            this, &Session::historyAppended);
    connect(_emulation, &Emulation::historyRebuilt,
            this, &Session::historyRebuilt);

    //connect teletype to emulation backend
    _shellProcess->setUtf8Mode(true);

    _connectPtySignals();

    //setup timer for monitoring session activity
    _monitorTimer = new QTimer(this);
    _monitorTimer->setSingleShot(true);
    connect(_monitorTimer, SIGNAL(timeout()), this, SLOT(monitorTimerDone()));

    // Coalesce live-resize bursts so the QML view can repaint immediately
    // while the PTY/shell only sees the settled size. A short interval lets
    // slow drag events leak repeated SIGWINCH updates, which makes prompts
    // redraw against every intermediate height and appear to follow the drag.
    _resizeTimer = new QTimer(this);
    _resizeTimer->setSingleShot(true);
    _resizeTimer->setInterval(200);
    connect(_resizeTimer, &QTimer::timeout, this, &Session::updateTerminalSize);
}

void Session::_connectPtySignals()
{
    connect(_shellProcess, &PtyInterface::receivedData, this, &Session::onReceiveBlock);
    connect(_emulation, &Emulation::sendData, _shellProcess, &PtyInterface::sendData);
    // When Ctrl+C (0x03) is sent while waiting for a prompt (e.g. during
    // SSH password auth in "Open in New Pane"), kill the shell process so
    // the pane auto-closes. Views are hidden first to prevent a flash of
    // error output. _wantedClose ensures done() emits finished().
    connect(_emulation, &Emulation::sendData, this, [this](const char *data, int len) {
        if (_waitingForPrompt) {
            for (int i = 0; i < len; i++) {
                if (data[i] == '\x03') {
                    _waitingForPrompt = false;
                    _promptBuffer.clear();
                    _pendingReadyText.clear();
                    _scrollPendingCount = 0;
                    _wantedClose = true;
                    for (auto *view : _views)
                        view->setVisible(false);
                    _shellProcess->kill();
                    return;
                }
            }
        }
    });
    connect(_emulation, &Emulation::lockPtyRequest, _shellProcess, &PtyInterface::lockPty);
    connect(_emulation, &Emulation::useUtf8Request, _shellProcess, &PtyInterface::setUtf8Mode);
    connect(_shellProcess, &PtyInterface::finished, this, &Session::done);

    auto *ppty = dynamic_cast<PersistentPty *>(_shellProcess);
    if (ppty) {
        connect(ppty, &PersistentPty::attachSizeAvailable, this,
                [this, ppty](int rows, int cols) {
                    if (!_emulation || rows <= 0 || cols <= 0)
                        return;

                    // Attach/replay can leave tracking views anchored above the
                    // live prompt until the first real local size is known.
                    // Fresh local sessions must NOT inherit this behavior.
                    if (!_hasEstablishedTerminalSize)
                        _shouldSnapViewsOnInitialSizeEstablish = true;

                    if (ppty->isAwaitingLocalSizeAfterAttach()) {
                        // Bootstrap: local view has never reported a size, so we have
                        // no "local cols" to preserve. The emulator has no existing
                        // content either, so using ATTACH_OK dims directly is safe —
                        // reflow on empty rows is a no-op. updateTerminalSize() will
                        // later recompute via the formula once the local view does
                        // report its real size.
                        //
                        // Cap BOTH rows and cols to defend against a misbehaving
                        // remote reporting absurd values during the brief window
                        // before the local view reports. We don't have localLines
                        // or localCols here (that's the definition of "bootstrap"),
                        // so we can't use the normal qMax(local, cappedRemote)
                        // pattern — just clamp both dimensions directly. The next
                        // updateTerminalSize call will correct them via the normal
                        // formula path once the local view's real dimensions are
                        // known.
                        constexpr int MAX_REMOTE_DRIVEN_ROWS = 500;
                        constexpr int MAX_REMOTE_DRIVEN_COLS = 1000;
                        const int cappedRows = qMin(static_cast<int>(rows),
                                                    MAX_REMOTE_DRIVEN_ROWS);
                        const int cappedCols = qMin(static_cast<int>(cols),
                                                    MAX_REMOTE_DRIVEN_COLS);
                        // Capture viewport pin flags BEFORE the resize, then
                        // snap tracking views back to the live edge AFTER, but
                        // only if the row count actually changed. This matches
                        // the pattern used by updateTerminalSize() and
                        // flushDeferredResize(); without it, growing the image
                        // here strands tracking views above the live prompt
                        // and the later effectivePtySizeChanged →
                        // updateTerminalSize pass sees no size delta, so it
                        // never re-pins the view.
                        const int previousEmulationLines =
                            _emulation->imageSize().height();
                        const QList<bool> wasAtEnd = captureViewsAtEndOfOutput();
                        _emulation->setImageSize(cappedRows, cappedCols);
                        if (_emulation->imageSize().height() != previousEmulationLines)
                            snapTrackingViewsToBottomByFlags(wasAtEnd);
                        return;
                    }

                    // Normal path: grow rows to accommodate the daemon's current PTY
                    // size, but KEEP COLUMNS AT LOCAL WIDTH. This lets replay process
                    // absolute CUP sequences (e.g. p10k's \e[40;1H) without clamping,
                    // while avoiding the destructive column reflow in
                    // Screen::resizeImage. Note that we do NOT gate on _remoteOwnsSize
                    // here: ownership is learned from MSG_SESSION_CONTROL_STATUS which
                    // arrives AFTER replay, so at this moment we don't yet know the
                    // session is remote-owned — but if the daemon reports PTY rows
                    // larger than our local view, someone is driving them bigger
                    // and we must grow to accommodate the upcoming replay.
                    const QSize local = _shellProcess->windowSize();  // (cols, rows)
                    const int localRows = local.height();
                    const int localCols = local.width();
                    const int targetRows = effectiveEmulationLines(localRows);
                    const bool newRemoteInflated = targetRows > localRows;
                    const QSize target(localCols, targetRows);
                    if (_emulation->imageSize() != target) {
                        // Same viewport re-pin pattern as the bootstrap branch
                        // above. Required because this lambda is the earliest
                        // point where the attach path can grow the emulator to
                        // the remote PTY's row count — if we let it happen
                        // without re-pinning, the follow-up
                        // effectivePtySizeChanged → updateTerminalSize pass
                        // sees no delta and skips snapTrackingViewsToBottomByFlags.
                        const int previousEmulationLines =
                            _emulation->imageSize().height();
                        const bool shouldRepin =
                            shouldRepinTrackingViewsAfterResize(_remoteInflatedEmulationActive,
                                                                newRemoteInflated);
                        const QList<bool> wasAtEnd = shouldRepin
                            ? captureViewsAtEndOfOutput()
                            : QList<bool>();
                        _emulation->setImageSize(targetRows, localCols);
                        if (shouldRepin &&
                            _emulation->imageSize().height() != previousEmulationLines)
                            snapTrackingViewsToBottomByFlags(wasAtEnd);
                    }
                    _remoteInflatedEmulationActive = newRemoteInflated;
                });
        connect(ppty, &PersistentPty::sessionIdChanged,
                this, &Session::sessionIdChanged);
        connect(ppty, &PersistentPty::sessionReattached,
                this, &Session::sessionReattached);
        connect(ppty, &PersistentPty::fontDataRequested,
                this, &Session::fontDataRequested);
        connect(ppty, &PersistentPty::remoteControlChanged,
                this, &Session::remoteControlChanged);
        connect(ppty, &PersistentPty::promptSourcesChanged,
                this, &Session::promptSourcesChanged);
        // Suppress primary-screen HistoryScroll growth during MSG_REPLAY_DATA
        // replay. The daemon's byte ring contains interleaved
        // \e[?1049h/\e[?1049l from TUI cycles (Claude CLI, vim, etc.); without
        // suppression, alt-screen content scatters into primary HistoryScroll
        // and accumulates duplicate copies after each reconnect. Cleared on
        // replayEnded — including the edge cases where PersistentPty force-
        // clears it from _onDaemonDisconnected / _onReconnectFailed if a
        // socket drop interrupts replay before MSG_REPLAY_END arrives.
        //
        // Conditional gating: only suppress if HistoryScroll already carries
        // content. Two cases at MSG_ATTACH_OK time:
        //   (a) Empty primary history => fresh Mac launch with no .enc cells
        //       restored (or .enc restore failed). Replay bytes are the ONLY
        //       source of scrollback and MUST populate HistoryScroll normally.
        //   (b) Primary history already populated => either .enc cells were
        //       restored via feedRenderedScrollback, or the session was live
        //       and we're reattaching after a transient disconnect. Replay
        //       bytes are gap content; suppress to avoid double-deposit on
        //       top of clean cells.
        connect(ppty, &PersistentPty::replayBegan, this, [this]() {
            if (!_emulation)
                return;
            // Blank lines are no content: a split's pane gets some as it is
            // laid out, and its whole history would be left out for them.
            if (!_emulation->dropBlankPrimaryHistory())
                _emulation->setSuppressPrimaryHistoryGrowth(true);
        });
        connect(ppty, &PersistentPty::replayEnded, this, [this]() {
            // Always clear: idempotent if we never set it (case (a) above).
            if (_emulation)
                _emulation->setSuppressPrimaryHistoryGrowth(false);
            // The rows of a saved .enc older than the replay go before it,
            // now that all of the replay is in (keepOlderScrollback()).
            putOlderScrollback();
        });

        // After daemon replay finishes, reassert cursor visibility so TUI
        // apps that died with \e[?25l don't leave the restored terminal
        // with an invisible cursor.
        connect(ppty, &PersistentPty::replayEnded,
                this, &Session::forceShowCursor);
        connect(ppty, &PersistentPty::replayEnded,
                this, &Session::discardReplayTitles);
        // The daemon sends MSG_CURSOR_VISIBILITY after replay to correct
        // DECTCEM state; forward it into the emulator.
        connect(ppty, &PersistentPty::cursorVisibilityFromDaemon,
                this, &Session::handleCursorVisibility);
        // Re-run updateTerminalSize whenever the daemon's PTY row tracker
        // (_remotePtyRows) may have changed in a way that affects the
        // max(local, remote) formula used by effectiveEmulationLines().
        connect(ppty, &PersistentPty::effectivePtySizeChanged,
                this, &Session::updateTerminalSize);
        // Remote-driven PTY resizes do NOT directly change the local emulator's
        // image size. The local emulator size is a function of the local view
        // geometry AND the daemon's current PTY row count, computed in
        // updateTerminalSize() via effectiveEmulationLines():
        //
        //     emulation_rows = max(local_view_rows, _remotePtyRows)  if _remotePtyRows > 0
        //                      local_view_rows                       otherwise
        //     emulation_cols = local_view_cols                       always
        //
        // The gate is `_remotePtyRows > 0`, NOT `_remoteOwnsSize`. _remotePtyRows is
        // kept in sync at three sources (handleAttachOk, handleSizeChanged, and
        // sendResizeAndTrack used by every direct sendResize call site), so for a
        // solo session it always equals _windowLines and the formula is a no-op.
        // During the attach window we don't yet know the ownership flag but we DO
        // know the daemon's PTY size from ATTACH_OK, and replay's absolute CUP
        // sequences need the rows BEFORE ownership is learned.
        //
        // The PTY's _windowLines/_windowCols tracks the local view size independently
        // so that on remote detach, the existing handleSessionControlStatus() restore
        // path can put the daemon PTY back at the Mac's current view dimensions.
        //
        // Columns are intentionally kept at the local width: changing columns would
        // trigger destructive scrollback reflow in Screen::resizeImage, and the
        // PROMPT_SP filter in PersistentPty::handleOutput already handles column
        // mismatch wrap correctly.

        // Mac-authoritative scrollback: when our HistoryScroll mutates,
        // forward the change as a delta or snapshot to attached remote
        // clients via PersistentPty → DaemonClient → daemon fanout.
        // Direct connection is intentional: emit during the originating
        // call so the push prefix's applies_after_output_seq is captured
        // in the same Qt event-loop turn as the bytes that produced the
        // mutation. Coalescing inside one PTY-read flush is handled
        // upstream in Emulation::receiveData by the
        // notifyHistoryChangesIfAny() trailer.
        connect(this, &Session::historyAppended,
                ppty, &PersistentPty::onSessionHistoryAppended);
        connect(this, &Session::historyRebuilt,
                ppty, &PersistentPty::onSessionHistoryRebuilt);
    }
}

WId Session::windowId() const
{
    // On Qt5, requesting window IDs breaks QQuickWidget and the likes,
    // for example, see the following bug reports:
    // https://bugreports.qt.io/browse/QTBUG-40765
    // https://codereview.qt-project.org/#/c/94880/
    return 0;
}

bool Session::_isReplayingScrollback() const
{
    auto *ppty = dynamic_cast<PersistentPty *>(_shellProcess);
    return ppty && ppty->isReplaying();
}

void Session::setDarkBackground(bool darkBackground)
{
    _hasDarkBackground = darkBackground;
}
bool Session::hasDarkBackground() const
{
    return _hasDarkBackground;
}
bool Session::isRunning() const
{
    return (_shellProcess != nullptr && _shellProcess->isRunning());
}

void Session::setProgram(const QString & program)
{
    _program = ShellCommand::expand(program);
}
void Session::setInitialWorkingDirectory(const QString & dir)
{
    _initialWorkingDir = ShellCommand::expand(dir);
}
void Session::setArguments(const QStringList & arguments)
{
    _arguments = ShellCommand::expand(arguments);
}

QList<TerminalDisplay *> Session::views() const
{
    return _views;
}

void Session::addView(TerminalDisplay * widget)
{
    Q_ASSERT( !_views.contains(widget) );

    _views.append(widget);

    if ( _emulation != nullptr ) {
        // connect emulation - view signals and slots
        connect(widget, &TerminalDisplay::keyPressedSignal, this,
                [this](QKeyEvent *, bool) {
                    flushDeferredResize();
                });
        connect(widget, &TerminalDisplay::sendStringToEmu, this,
                [this](const char *) {
                    flushDeferredResize();
                });
        connect( widget , &TerminalDisplay::keyPressedSignal, _emulation ,
                 &Emulation::sendKeyEvent);
        connect( widget , SIGNAL(mouseSignal(int,int,int,int)) , _emulation ,
                 SLOT(sendMouseEvent(int,int,int,int)) );
        connect( widget , SIGNAL(sendStringToEmu(const char *)) , _emulation ,
                 SLOT(sendString(const char *)) );

        // allow emulation to notify view when the foreground process
        // indicates whether or not it is interested in mouse signals
        connect( _emulation , SIGNAL(programUsesMouseChanged(bool)) , widget ,
                 SLOT(setUsesMouse(bool)) );

        widget->setUsesMouse( _emulation->programUsesMouse() );

        connect( _emulation , SIGNAL(programBracketedPasteModeChanged(bool)) ,
                 widget , SLOT(setBracketedPasteMode(bool)) );

        widget->setBracketedPasteMode(_emulation->programBracketedPasteMode());

        connect( _emulation , SIGNAL(programAlternateScreenChanged(bool)) ,
                 widget , SLOT(setAlternateScreen(bool)) );

        widget->setAlternateScreen(_emulation->programAlternateScreen());

        ScreenWindow *window = _emulation->createWindow();
        widget->setScreenWindow(window);
        // Its window on the output goes with it: a view may come and go while
        // the session runs on.
        connect(widget, &QObject::destroyed, _emulation, [emulation = _emulation, window] {
            emulation->removeWindow(window);
        });
        connect(_emulation, &Emulation::imageSizeChanged, widget, &TerminalDisplay::sessionSizeChanged);
        emit widget->sessionSizeChanged();
    }

    //connect view signals and slots
    QObject::connect( widget ,SIGNAL(changedContentSizeSignal(int,int)),this,
                      SLOT(onViewSizeChange(int,int)));

    QObject::connect( widget ,SIGNAL(destroyed(QObject *)) , this ,
                      SLOT(viewDestroyed(QObject *)) );
//slot for close
    //QObject::connect(this, SIGNAL(finished()), widget, SLOT(close()));

}

void Session::viewDestroyed(QObject * view)
{
    TerminalDisplay * display = (TerminalDisplay *)view;

    Q_ASSERT( _views.contains(display) );

    removeView(display);
}

void Session::removeView(TerminalDisplay * widget)
{
    _views.removeAll(widget);

    disconnect(widget,nullptr,this,nullptr);

    if ( _emulation != nullptr ) {
        // disconnect
        //  - key presses signals from widget
        //  - mouse activity signals from widget
        //  - string sending signals from widget
        //
        //  ... and any other signals connected in addView()
        disconnect( widget, nullptr, _emulation, nullptr);

        // disconnect state change signals emitted by emulation
        disconnect( _emulation , nullptr , widget , nullptr);
    }

    // For PersistentPty sessions, do NOT auto-close when views are removed.
    // During app shutdown, views are destroyed before sessions, and calling
    // close() here would send DESTROY, killing the daemon session.
    // For local Pty sessions, the session will be cleaned up by the destructor.
    if ( _views.count() == 0 && !_usePersistentPty ) {
        close();
    }
}

void Session::run()
{
    _shouldSnapViewsOnInitialSizeEstablish = false;
    _remoteInflatedEmulationActive = false;

    // Upon a KPty error, there is no description on what that error was...
    // Check to see if the given program is executable.

    // If _program is not set or doesn't exist, fall back to $SHELL, then /bin/sh.
    QString exec = QString::fromLocal8Bit(QFile::encodeName(_program));
    // if 'exec' is not specified, fall back to default shell.  if that
    // is not set then fall back to /bin/sh

    // here we expect full path. If there is no fullpath let's expect it's
    // a custom shell (eg. python, etc.) available in the PATH.
    if (exec.startsWith(QLatin1Char('/')) || exec.isEmpty())
    {
        const QString defaultShell{QLatin1String("/bin/sh")};

        QFile excheck(exec);
        if ( exec.isEmpty() || !excheck.exists() ) {
            exec = QString::fromLocal8Bit(qgetenv("SHELL"));
        }
        excheck.setFileName(exec);

        if ( exec.isEmpty() || !excheck.exists() ) {
            qWarning() << "Neither default shell nor $SHELL is set to a correct path. Fallback to" << defaultShell;
            exec = defaultShell;
        }
    }

    // _arguments sometimes contain ("") so isEmpty()
    // or count() does not work as expected...
    QString argsTmp(_arguments.join(QLatin1Char(' ')).trimmed());
    QStringList arguments;
    arguments << exec;
    if (argsTmp.length())
        arguments << _arguments;

    QString workDir = _initialWorkingDir.isEmpty() ? QDir::currentPath() : _initialWorkingDir;

    _shellProcess->setFlowControlEnabled(_flowControl);
    _shellProcess->setErase(_emulation->eraseChar());

    // this is not strictly accurate use of the COLORFGBG variable.  This does not
    // tell the terminal exactly which colors are being used, but instead approximates
    // the color scheme as "black on white" or "white on black" depending on whether
    // the background color is deemed dark or not
    QString backgroundColorHint = _hasDarkBackground ? QLatin1String("COLORFGBG=15;0") : QLatin1String("COLORFGBG=0;15");

    /* if we do all the checking if this shell exists then we use it ;)
     * Dont know about the arguments though.. maybe youll need some more checking im not sure
     */
    QStringList env = _environment;
    env << backgroundColorHint;
    // The local Pty a failed daemon session falls back to gets its own.
    QStringList localEnv = env;
    addShellIntegration(env, exec, !dynamic_cast<PersistentPty *>(_shellProcess));
    addShellIntegration(localEnv, exec, true);

    // Start the program at the size its view already has, rather than at the
    // PTY's 24x80 fallback and a resize once the view's size comes through.
    // Only a view that may set the size counts (see updateTerminalSize).
    bool seededSize = false;
    if (_shellProcess->windowSize().height() <= 0 || _shellProcess->windowSize().width() <= 0) {
        int seedLines = -1;
        int seedColumns = -1;
        for (TerminalDisplay *view : std::as_const(_views)) {
            if (view->onlooker() || !(view->isVisible() || view->backgroundSizeActive())
                    || view->lines() < 2 || view->columns() < 2)
                continue;
            seedLines = (seedLines == -1) ? view->lines() : qMin(seedLines, view->lines());
            seedColumns = (seedColumns == -1) ? view->columns() : qMin(seedColumns, view->columns());
        }
        if (seedLines > 0 && seedColumns > 0) {
            _shellProcess->setWindowSize(seedLines, seedColumns);
            seededSize = true;
            // The emulator, 40x80 until now, too, before the program starts:
            // what it prints first can come before start() returns, and zsh
            // pads its first line to the PTY's width. On 80 columns that
            // wrapped, and the prompt after it went to column 80 of the first
            // line once the emulator was widened.
            const bool rowsChange = _emulation->imageSize().height() != seedLines;
            const QList<bool> wasAtEnd = captureViewsAtEndOfOutput();
            _emulation->setImageSize(seedLines, seedColumns);
            if (rowsChange)
                snapTrackingViewsToBottomByFlags(wasAtEnd);
        }
    }

    int result = _shellProcess->start(exec,
                                      arguments,
                                      env,
                                      workDir,
                                      windowId(),
                                      _addToUtmp);

    // Graceful degradation: if PersistentPty fails (daemon unreachable),
    // fall back to a local Pty so the terminal still works.
    if (result < 0 && dynamic_cast<PersistentPty *>(_shellProcess)) {
        qWarning() << "PersistentPty failed, falling back to local Pty";
        _shellProcess->disconnect(this);
        _emulation->disconnect(_shellProcess);
        delete _shellProcess;

        _shellProcess = new Pty();
        ptySlaveFd = _shellProcess->slaveFd();
        _shellProcess->setUtf8Mode(true);
        _connectPtySignals();

        _shellProcess->setFlowControlEnabled(_flowControl);
        _shellProcess->setErase(_emulation->eraseChar());

        result = _shellProcess->start(exec, arguments,
                                      localEnv,
                                      workDir, windowId(), _addToUtmp);

        // Say so only when a daemon is running and refused this app as another
        // version: with no daemon at all, as in a build without one, the local
        // shell is all there is and stays quiet.
        if (result >= 0 && DaemonClient::instance()->refusedForVersion()) {
            const char *msg = "\033[33m[Session daemon is a different version — this shell won't persist]\033[0m\r\n\r\n";
            _emulation->receiveData(msg, strlen(msg));
        }
    }

    if (result < 0) {
        qDebug() << "CRASHED! result: " << result;
        return;
    }

    _shellProcess->setWriteable(false);  // We are reachable via kwrited.
    // The view may have changed size during start(), which runs an event loop.
    if (seededSize)
        _resizeTimer->start();
    emit started();
}

void Session::runEmptyPTY()
{
    _shellProcess->setFlowControlEnabled(_flowControl);
    _shellProcess->setErase(_emulation->eraseChar());
    _shellProcess->setWriteable(false);

    // disconnect send data from emulator to internal terminal process
    disconnect( _emulation,SIGNAL(sendData(const char *,int)),
                _shellProcess, SLOT(sendData(const char *,int)) );

    _shellProcess->setEmptyPTYProperties();
    emit started();
}

void Session::setUserTitle( int what, const QString & caption )
{
    // Replayed OSC title bytes are historical; suppress them so attention
    // prefixes ("* claude") restored from scrollback don't bump pane badges.
    if (_isReplayingScrollback())
        return;

    //set to true if anything is actually changed (eg. old _nameTitle != new _nameTitle )
    bool modified = false;

    // (btw: what=0 changes _userTitle and icon, what=1 only icon, what=2 only _nameTitle
    if ((what == 0) || (what == 2)) {
        _isTitleChanged = true;
        if ( _userTitle != caption ) {
            _userTitle = caption;
            modified = true;
        }
    }

    if ((what == 0) || (what == 1)) {
        _isTitleChanged = true;
        if ( _iconText != caption ) {
            _iconText = caption;
            modified = true;
        }
    }

    if (what == 11) {
        QString colorString = caption.section(QLatin1Char(';'),0,0);
        //qDebug() << __FILE__ << __LINE__ << ": setting background colour to " << colorString;
        QColor backColor = QColor(colorString);
        if (backColor.isValid()) { // change color via \033]11;Color\007
            if (backColor != _modifiedBackground) {
                _modifiedBackground = backColor;

                // bail out here until the code to connect the terminal display
                // to the changeBackgroundColor() signal has been written
                // and tested - just so we don't forget to do this.
                Q_ASSERT( 0 );

                emit changeBackgroundColorRequest(backColor);
            }
        }
    }

    if (what == 30) {
        _isTitleChanged = true;
        if ( _nameTitle != caption ) {
            setTitle(Session::NameRole,caption);
            return;
        }
    }

    if (what == 31) {
        QString cwd=caption;
        static const QRegularExpression homeRegExp{"^~"_L1};
        cwd = cwd.replace(homeRegExp, QDir::homePath());
        emit openUrlRequest(cwd);
    }

    // change icon via \033]32;Icon\007
    if (what == 32) {
        _isTitleChanged = true;
        if ( _iconName != caption ) {
            _iconName = caption;

            modified = true;
        }
    }

    // OSC 9 (iTerm2), OSC 99 (kitty), OSC 777 (rxvt-unicode) — notification
    // requests. Treat them as bell events so badges and dock icons update.
    if (what == 9 || what == 99 || what == 777) {
        emit bellRequest(caption);
        return;
    }

    if (what == 50) {
        emit profileChangeCommandReceived(caption);
        return;
    }

    if ( modified ) {
        emit titleChanged();
    }
}

QString Session::userTitle() const
{
    return _userTitle;
}
void Session::setTabTitleFormat(TabTitleContext context , const QString & format)
{
    if ( context == LocalTabTitle ) {
        _localTabTitleFormat = format;
    } else if ( context == RemoteTabTitle ) {
        _remoteTabTitleFormat = format;
    }
}
QString Session::tabTitleFormat(TabTitleContext context) const
{
    if ( context == LocalTabTitle ) {
        return _localTabTitleFormat;
    } else if ( context == RemoteTabTitle ) {
        return _remoteTabTitleFormat;
    }

    return QString();
}

void Session::monitorTimerDone()
{
    //FIXME: The idea here is that the notification popup will appear to tell the user than output from
    //the terminal has stopped and the popup will disappear when the user activates the session.
    //
    //This breaks with the addition of multiple views of a session.  The popup should disappear
    //when any of the views of the session becomes active


    //FIXME: Make message text for this notification and the activity notification more descriptive.
    if (_monitorSilence) {
        emit silence();
        emit stateChanged(NOTIFYSILENCE);
    } else {
        emit stateChanged(NOTIFYNORMAL);
    }

    _notifiedActivity=false;
}

void Session::activityStateSet(int state)
{
    if (_isReplayingScrollback() &&
        (state == NOTIFYBELL || state == NOTIFYACTIVITY || state == NOTIFYSILENCE)) {
        return;
    }

    if (state==NOTIFYBELL) {
        emit bellRequest(tr("Bell in session '%1'").arg(_nameTitle));
    } else if (state==NOTIFYACTIVITY) {
        if (_monitorSilence) {
            _monitorTimer->start(_silenceSeconds*1000);
        }

        if ( _monitorActivity ) {
            //FIXME:  See comments in Session::monitorTimerDone()
            if (!_notifiedActivity) {
                _notifiedActivity=true;
                emit activity();
            }
        }
    }

    if ( state==NOTIFYACTIVITY && !_monitorActivity ) {
        state = NOTIFYNORMAL;
    }
    if ( state==NOTIFYSILENCE && !_monitorSilence ) {
        state = NOTIFYNORMAL;
    }

    emit stateChanged(state);
}

void Session::onViewSizeChange(int height, int width)
{
    Q_UNUSED(height)
    Q_UNUSED(width)
    // Restart the coalesce timer so rapid consecutive size changes
    // (e.g. StackLayout visibility toggle) only produce one SIGWINCH.
    _resizeTimer->start();
}
void Session::onEmulationSizeChange(QSize size)
{
    setSize(size);
}

void Session::updateTerminalSize()
{
    QListIterator<TerminalDisplay *> viewIter(_views);

    int minLines = -1;
    int minColumns = -1;
    int fallbackLines = -1;
    int fallbackColumns = -1;

    // minimum number of lines and columns that views require for
    // their size to be taken into consideration ( to avoid problems
    // with new view widgets which haven't yet been set to their correct size )
    const int VIEW_LINES_THRESHOLD = 2;
    const int VIEW_COLUMNS_THRESHOLD = 2;

    // Select largest number of lines and columns that will fit in all visible views.
    // Hidden views are skipped so a transient size never reaches the PTY --
    // except a background tab's, which has the shown tab's size
    // (backgroundSizeActive), so a program started there sees the size it
    // will be shown at.
    while ( viewIter.hasNext() ) {
        TerminalDisplay * view = viewIter.next();
        if (view->onlooker())
            continue;
        if (view->lines() >= VIEW_LINES_THRESHOLD &&
                view->columns() >= VIEW_COLUMNS_THRESHOLD) {
            fallbackLines = (fallbackLines == -1) ? view->lines() : qMin(fallbackLines, view->lines());
            fallbackColumns = (fallbackColumns == -1) ? view->columns() : qMin(fallbackColumns, view->columns());
        }
        if ( (view->isVisible() || view->backgroundSizeActive()) &&
                view->lines() >= VIEW_LINES_THRESHOLD &&
                view->columns() >= VIEW_COLUMNS_THRESHOLD ) {
            minLines = (minLines == -1) ? view->lines() : qMin( minLines , view->lines() );
            minColumns = (minColumns == -1) ? view->columns() : qMin( minColumns , view->columns() );
        }
    }

    const QSize existingSize = _shellProcess->windowSize();
    const bool needsInitialSize = existingSize.height() <= 0 || existingSize.width() <= 0;
    const bool establishingInitialSize = !_hasEstablishedTerminalSize;
    // Restored background tabs may still be hidden when they attach. If the PTY
    // does not have a size yet, seed it from the tab's own view instead of waiting
    // for visibility and accidentally replaying against a 0x0 terminal.
    if ((minLines <= 0 || minColumns <= 0) && needsInitialSize &&
            fallbackLines > 0 && fallbackColumns > 0) {
        minLines = fallbackLines;
        minColumns = fallbackColumns;
    }

    // backend emulation must have a _terminal of at least 1 column x 1 line in size
    if ( minLines > 0 && minColumns > 0 ) {
        if (shouldDeferResizeCommit(minLines, minColumns)) {
            // PTY row change is deferred; pending raw local rows/cols stored.
            _deferredShellResize = QSize(minColumns, minLines);
            setViewResizeFrozen(true);

            // PTY col still syncs immediately if it changed; rows stay deferred.
            // This also runs _remotePtyCols through sendResizeAndTrack (solo
            // session path), keeping the tracker's cols fresh.
            if (minColumns != existingSize.width()) {
                _shellProcess->setWindowSize(existingSize.height(), minColumns);
                _hasEstablishedTerminalSize = true;
            }

            // Emulator: apply the formula AFTER the (possible) PTY-col sync
            // above, so effectiveEmulationLines reads the freshest tracker
            // state available. The emulator must NOT defer — if the effective
            // size differs from current (because cols changed OR because the
            // effective row count grew under remote ownership), apply it now.
            const int emulationLines = effectiveEmulationLines(minLines);
            const bool newRemoteInflated = emulationLines > minLines;
            const int targetDisplayLines = newRemoteInflated
                ? emulationLines
                : _emulation->imageSize().height();
            const QSize targetEmuSize(minColumns, targetDisplayLines);
            if (_emulation->imageSize() != targetEmuSize) {
                const int previousEmulationLines = _emulation->imageSize().height();
                const bool shouldRepin =
                    shouldRepinTrackingViewsAfterResize(_remoteInflatedEmulationActive,
                                                        newRemoteInflated);
                const QList<bool> wasAtEnd = shouldRepin
                    ? captureViewsAtEndOfOutput()
                    : QList<bool>();
                _emulation->setImageSize(targetDisplayLines, minColumns);
                if (shouldRepin &&
                    _emulation->imageSize().height() != previousEmulationLines)
                    snapTrackingViewsToBottomByFlags(wasAtEnd);
            }
            _remoteInflatedEmulationActive = newRemoteInflated;
        } else {
            _deferredShellResize = QSize();
            bool shouldSnapAfterInitialSizeEstablish =
                _shouldSnapViewsOnInitialSizeEstablish;

            // Step 1: tell the PTY about the new local size. Under the
            // Mac-authoritative size policy this ALWAYS runs setWindowSize →
            // sendResizeAndTrack → _remotePtyRows = minLines, whether or not a
            // remote client is attached (the daemon honors local resizes and
            // ignores remote ones). The tracker is therefore correct for the
            // formula evaluation that follows.
            _shellProcess->setWindowSize(minLines, minColumns);

            // Step 2: compute the formula with the fresh tracker. In steady
            // state _remotePtyRows tracks the Mac size, so
            // qMax(minLines, _remotePtyRows) = minLines (no-op). The max()
            // only grows rows during the transient attach window before the
            // local size has propagated.
            const int emulationLines = effectiveEmulationLines(minLines);
            const bool newRemoteInflated = emulationLines > minLines;
            const QSize targetEmuSize(minColumns, emulationLines);

            // Step 3: size the emulator.
            if (_emulation->imageSize() != targetEmuSize) {
                const int previousEmulationLines = _emulation->imageSize().height();
                const bool shouldRepin =
                    shouldRepinTrackingViewsAfterResize(_remoteInflatedEmulationActive,
                                                        newRemoteInflated);
                const QList<bool> wasAtEnd = shouldRepin
                    ? captureViewsAtEndOfOutput()
                    : QList<bool>();
                _emulation->setImageSize(emulationLines, minColumns);
                if (shouldRepin &&
                    _emulation->imageSize().height() != previousEmulationLines)
                    snapTrackingViewsToBottomByFlags(wasAtEnd);

                // Fresh local sessions bootstrap the emulator at 40 rows
                // before the first real widget size arrives. If that first
                // size is smaller, resizeImageLegacy() preserves the overflow
                // above the screen as history, which leaves a brand-new
                // window anchored at the top of a synthetic transcript.
                // Snap once here so the live prompt lands at the bottom,
                // but keep later ordinary shrink/grow behavior unchanged.
                if (establishingInitialSize &&
                    !_shouldSnapViewsOnInitialSizeEstablish &&
                    previousEmulationLines > emulationLines)
                    shouldSnapAfterInitialSizeEstablish = true;
            }
            _remoteInflatedEmulationActive = newRemoteInflated;

            _hasEstablishedTerminalSize = true;
            setViewResizeFrozen(false);
            if (establishingInitialSize) {
                // Replay can leave a restored session anchored at the top of the
                // transcript. Fresh local sessions also need a one-time snap if
                // the first real size shrinks the bootstrap 40-row emulator and
                // creates synthetic history above the prompt.
                if (shouldSnapAfterInitialSizeEstablish)
                    snapTrackingViewsToBottom();
                _shouldSnapViewsOnInitialSizeEstablish = false;
            }
        }
    }
}

void Session::flushDeferredResize()
{
    if (!_deferredShellResize.isValid())
        return;

    const int deferredLines = _deferredShellResize.height();
    const int deferredCols = _deferredShellResize.width();

    // Step 1: update PTY (and tracker via sendResizeAndTrack in solo case).
    _shellProcess->setWindowSize(deferredLines, deferredCols);

    // Step 2: formula reads the fresh tracker.
    const int emulationLines = effectiveEmulationLines(deferredLines);
    const bool newRemoteInflated = emulationLines > deferredLines;

    // Step 3: apply to emulator.
    const int previousEmulationLines = _emulation->imageSize().height();
    const bool shouldRepin =
        shouldRepinTrackingViewsAfterResize(_remoteInflatedEmulationActive,
                                            newRemoteInflated);
    const QList<bool> wasAtEnd = shouldRepin
        ? captureViewsAtEndOfOutput()
        : QList<bool>();
    _emulation->setImageSize(emulationLines, deferredCols);
    if (shouldRepin &&
        _emulation->imageSize().height() != previousEmulationLines)
        snapTrackingViewsToBottomByFlags(wasAtEnd);
    _remoteInflatedEmulationActive = newRemoteInflated;

    _deferredShellResize = QSize();
    _hasEstablishedTerminalSize = true;
    setViewResizeFrozen(false);
}

int Session::effectiveEmulationLines(int localLines) const
{
    // Default: emulator rows match the local view's rows.
    int emulationLines = localLines;

    // Exception: when the daemon's PTY has more rows than the local view,
    // grow the emulator to max(local, daemon_pty) so the shell's absolute
    // CUP redraws (e.g. p10k's SIGWINCH handler) don't get clamped to the
    // local last row and destructively stamp the prompt onto it. Cap at a
    // sane max to prevent memory exhaustion from a misbehaving peer.
    //
    // Note: gated on _remotePtyRows > 0, NOT _remoteOwnsSize. During the
    // attach window (ATTACH_OK → ... → SESSION_CONTROL_STATUS), we don't
    // yet know the ownership flag but we DO know the daemon's PTY size,
    // and replay data arriving in that window uses absolute CUP sequences
    // that would otherwise clamp.
    //
    // For a normal solo local session, _remotePtyRows ends up equal to
    // the local view rows (set by handleAttachOk from ATTACH_OK or by
    // sendResizeAndTrack on every local resize), so qMax(localLines,
    // _remotePtyRows) is a no-op.
    //
    // Row cap: the cap only bounds the REMOTE contribution, not the final
    // result. A legitimate local view taller than MAX_REMOTE_DRIVEN_ROWS
    // must not be clamped — the cap exists to defend against a misbehaving
    // remote reporting absurd values (e.g. 10000 rows), NOT to impose an
    // upper bound on the Mac's own window. Applying qMin to the final
    // max() result would shrink legitimate tall local windows below their
    // real size in solo sessions where _remotePtyRows equals localLines.
    constexpr int MAX_REMOTE_DRIVEN_ROWS = 500;
    if (auto *ppty = dynamic_cast<PersistentPty *>(_shellProcess)) {
        if (ppty->remotePtyRows() > 0) {
            const int cappedRemote = qMin(ppty->remotePtyRows(),
                                          MAX_REMOTE_DRIVEN_ROWS);
            emulationLines = qMax(localLines, cappedRemote);
        }
    }
    return emulationLines;
}

bool Session::shouldRepinTrackingViewsAfterResize(bool hadRemoteInflation,
                                                  bool hasRemoteInflation) const
{
    // Only force a live-edge snap when the emulator is transitioning into or
    // out of a height that is larger than the local view because of remote
    // PTY rows. This avoids treating the emulator's built-in default size
    // (40 rows before the first real local size arrives) as a remote-driven
    // inflation and also preserves the old viewport behavior for plain local
    // deferred resizes.
    return hadRemoteInflation || hasRemoteInflation;
}

QList<bool> Session::captureViewsAtEndOfOutput() const
{
    // Capture per-view "is at the live edge" flags. The result is a
    // parallel list to _views; use the returned QList as input to
    // snapTrackingViewsToBottomByFlags() after the resize. This MUST be
    // called BEFORE any resize that changes the emulator's row count,
    // because the resize itself can move tracking views off the live
    // edge (the viewport's line number is absolute in the buffer, and
    // grow/shrink shifts where "bottom" is).
    QList<bool> result;
    result.reserve(_views.size());
    for (TerminalDisplay *view : std::as_const(_views)) {
        ScreenWindow *window = view ? view->screenWindow() : nullptr;
        result.append(window && window->atEndOfOutput());
    }
    return result;
}

void Session::snapTrackingViewsToBottomByFlags(const QList<bool> &wasAtEnd)
{
    // Re-pin views that were at the live edge before the resize captured
    // in wasAtEnd. Views that were NOT at the edge (user was scrolled
    // back reading history) are intentionally left alone — don't yank
    // the user away from what they're reading.
    int i = 0;
    for (TerminalDisplay *view : std::as_const(_views)) {
        const bool shouldSnap = (i < wasAtEnd.size()) && wasAtEnd[i];
        ++i;
        if (!shouldSnap || !view) continue;
        ScreenWindow *window = view->screenWindow();
        if (!window || !window->trackOutput()) continue;
        window->scrollTo(window->lineCount());
        view->updateImage();
        view->processFilters();
    }
}

void Session::snapTrackingViewsToBottom()
{
    for (TerminalDisplay *view : std::as_const(_views)) {
        if (!view)
            continue;

        ScreenWindow *window = view->screenWindow();
        if (!window || !window->trackOutput())
            continue;

        window->scrollTo(window->lineCount());
        view->updateImage();
        view->processFilters();
    }
}

bool Session::shouldDeferResizeCommit(int lines, int columns)
{
    const QSize requestedSize(columns, lines);
    if (lines <= 0 || columns <= 0)
        return false;

    const QSize currentSize = _shellProcess->windowSize();
    if (!currentSize.isValid())
        return false;

    if (_emulation->programAlternateScreen())
        return false;

    const bool sizeChanged = requestedSize != currentSize;
    const bool rowsChanged = lines != currentSize.height();
    const int localShellPid = processId();
    const int fgPid = foregroundProcessId();
    const bool persistentBackend = dynamic_cast<PersistentPty *>(_shellProcess) != nullptr;

    // The first local size sync after opening or reattaching should apply
    // immediately. Deferring that initial resize preserves the old PTY row
    // count on screen and can leave the prompt stranded partway down a new
    // window before the user has even resized anything.
    if (!_hasEstablishedTerminalSize)
        return false;

    if (!sizeChanged)
        return false;

    if (!rowsChanged)
        return false;

    if (localShellPid > 0)
        return localShellPid == fgPid;

    if (persistentBackend && updateForegroundProcessInfo()) {
        bool ok = false;
        const QString foregroundName = _foregroundProcessInfo->name(&ok);
        return ok && isInteractiveShellProcess(foregroundName);
    }

    if (persistentBackend && _lastKnownForegroundWasInteractiveShell)
        return true;

    return persistentBackend && _hasEstablishedTerminalSize && fgPid <= 0;
}

void Session::setViewResizeFrozen(bool frozen)
{
    for (TerminalDisplay *view : std::as_const(_views)) {
        if (view)
            view->setScreenWindowResizeFrozen(frozen);
    }
}

bool Session::shouldDeferResize(int lines, int columns)
{
    return shouldDeferResizeCommit(lines, columns);
}

void Session::refresh()
{
    // attempt to get the shell process to redraw the display
    //
    // this requires the program running in the shell
    // to cooperate by sending an update in response to
    // a window size change
    //
    // the window size is changed twice, first made slightly larger and then
    // resized back to its normal size so that there is actually a change
    // in the window size (some shells do nothing if the
    // new and old sizes are the same)
    //
    // if there is a more 'correct' way to do this, please
    // send an email with method or patches to konsole-devel@kde.org

    const QSize existingSize = _shellProcess->windowSize();
    _shellProcess->setWindowSize(existingSize.height(),existingSize.width()+1);
    _shellProcess->setWindowSize(existingSize.height(),existingSize.width());
}

bool Session::sendSignal(int signal)
{
    return _shellProcess->sendSignal(signal);
}

void Session::close()
{
    _autoClose = true;
    _wantedClose = true;

    if (isRunning())
    {
        _shellProcess->requestClose();
    }
    else
    {
        // The program has finished, but a daemon-backed session OUTLIVES it:
        // crt-sessiond keeps the record and its PTY master for as long as a
        // client holds the session, and it has no way to know the tab has gone.
        // Without this the app leaks one phantom session -- and one fd -- per
        // tab that ended by itself, for as long as it runs.
        // requestClose() sends nothing when there is no session id, so the
        // local-Pty case is unaffected.
        if (auto *persistent = dynamic_cast<PersistentPty *>(_shellProcess))
            persistent->requestClose();
        // terminal process has finished, just close the session
        QTimer::singleShot(1, this, SIGNAL(finished()));
    }
}

void Session::sendText(const QString & text) const
{
    _emulation->sendText(text);
}

void Session::sendTextSynthetic(const QString & text) const
{
    _emulation->sendTextSynthetic(text);
}

void Session::sendKeyEvent(QKeyEvent* e) const
{
    _emulation->sendKeyEvent(e, false);
}

Session::~Session()
{
    if (_shellProcess) {
        if (_usePersistentPty) {
            // PersistentPty: skip close() — destructor sends DETACH, allowing
            // daemon sessions to survive for reattachment.
            _shellProcess->disconnect();
        } else {
            // Regular Pty: must close() to terminate the process before
            // QProcess::~QProcess() runs (avoids signal-during-destruction crash).
            close();
        }
    }
    delete _emulation;
    delete _shellProcess;
}

void Session::setProfileKey(const QString & key)
{
    _profileKey = key;
    emit profileChanged(key);
}
QString Session::profileKey() const
{
    return _profileKey;
}

void Session::done(int exitCode, PtyExitStatus exitStatus)
{
    // Daemon connection lost — auto-restart with new shell
    if (exitCode == -2 && dynamic_cast<PersistentPty *>(_shellProcess)) {
        const char *msg = "\r\n\033[33m[Session disconnected — starting new shell]\033[0m\r\n\r\n";
        _emulation->receiveData(msg, strlen(msg));

        // Reset prompt-detection state from the dead session
        _waitingForPrompt = false;
        _pendingReadyText.clear();
        _promptBuffer.clear();
        _promptTokens.clear();
        _scrollPendingCount = 0;

        QTimer::singleShot(0, this, [this]() { run(); });
        return;
    }

    if (!_autoClose) {
        _userTitle = QString::fromLatin1("This session is done. Finished");
        emit titleChanged();
        return;
    }

    // message is not being used. But in the original kpty.cpp file
    // (https://cgit.kde.org/kpty.git/) it's part of a notification.
    // So, we make it translatable, hoping that in the future it will
    // be used in some kind of notification.
    QString message;
    if (!_wantedClose || exitCode != 0) {

        if (exitStatus == PtyExitStatus::NormalExit) {
            message = tr("Session '%1' exited with code %2.").arg(_nameTitle).arg(exitCode);
        } else {
            message = tr("Session '%1' crashed.").arg(_nameTitle);
        }
    }

    if ( !_wantedClose && exitStatus != PtyExitStatus::NormalExit )
        message = tr("Session '%1' exited unexpectedly.").arg(_nameTitle);
    else
        emit finished();
}

Emulation * Session::emulation() const
{
    return _emulation;
}

QString Session::keyBindings() const
{
    return _emulation->keyBindings();
}

QStringList Session::environment() const
{
    return _environment;
}

void Session::setEnvironment(const QStringList & environment)
{
    _environment = environment;
}

int Session::sessionId() const
{
    return _sessionId;
}

void Session::setKeyBindings(const QString & id)
{
    _emulation->setKeyBindings(id);
}

void Session::setTitle(TitleRole role , const QString & newTitle)
{
    if ( title(role) != newTitle ) {
        if ( role == NameRole ) {
            _nameTitle = newTitle;
        } else if ( role == DisplayedTitleRole ) {
            _displayTitle = newTitle;
        }

        emit titleChanged();
    }
}

QString Session::title(TitleRole role) const
{
    if ( role == NameRole ) {
        return _nameTitle;
    } else if ( role == DisplayedTitleRole ) {
        return _displayTitle;
    } else {
        return QString();
    }
}

void Session::setIconName(const QString & iconName)
{
    if ( iconName != _iconName ) {
        _iconName = iconName;
        emit titleChanged();
    }
}

void Session::setIconText(const QString & iconText)
{
    _iconText = iconText;
    //kDebug(1211)<<"Session setIconText " <<  _iconText;
}

QString Session::iconName() const
{
    return _iconName;
}

QString Session::iconText() const
{
    return _iconText;
}

bool Session::isTitleChanged() const
{
    return _isTitleChanged;
}

void Session::setHistoryType(const HistoryType & hType)
{
    _emulation->setHistory(hType);
}

const HistoryType & Session::historyType() const
{
    return _emulation->history();
}

void Session::clearHistory()
{
    _emulation->clearHistory();
}

bool Session::canClearHistory() const
{
    auto *ppty = dynamic_cast<PersistentPty *>(_shellProcess);
    return !ppty || ppty->canClearHistory();
}

bool Session::clearHistoryKeepingScreen()
{
    auto *ppty = dynamic_cast<PersistentPty *>(_shellProcess);
    if (ppty && !ppty->clearHistory(_emulation->screenAsBytes()))
        return false;
    // Rows of the saved history still waiting for the replay's end
    // (keepOlderScrollback) would bring the history back.
    _olderScrollback.clear();
    _emulation->clearHistory();
    return true;
}

QStringList Session::arguments() const
{
    return _arguments;
}

QString Session::program() const
{
    return _program;
}

// unused currently
bool Session::isMonitorActivity() const
{
    return _monitorActivity;
}
// unused currently
bool Session::isMonitorSilence()  const
{
    return _monitorSilence;
}

void Session::setMonitorActivity(bool _monitor)
{
    _monitorActivity=_monitor;
    _notifiedActivity=false;

    activityStateSet(NOTIFYNORMAL);
}

void Session::setMonitorSilence(bool _monitor)
{
    if (_monitorSilence==_monitor) {
        return;
    }

    _monitorSilence=_monitor;
    if (_monitorSilence) {
        _monitorTimer->start(_silenceSeconds*1000);
    } else {
        _monitorTimer->stop();
    }

    activityStateSet(NOTIFYNORMAL);
}

void Session::setMonitorSilenceSeconds(int seconds)
{
    _silenceSeconds=seconds;
    if (_monitorSilence) {
        _monitorTimer->start(_silenceSeconds*1000);
    }
}

void Session::setAddToUtmp(bool set)
{
    _addToUtmp = set;
}

void Session::setFlowControlEnabled(bool enabled)
{
    if (_flowControl == enabled) {
        return;
    }

    _flowControl = enabled;

    if (_shellProcess) {
        _shellProcess->setFlowControlEnabled(_flowControl);
    }

    emit flowControlEnabledChanged(enabled);
}
bool Session::flowControlEnabled() const
{
    return _flowControl;
}

void Session::onReceiveBlock( const char * buf, int len )
{
    _checkForPrompt(buf, len);
    _emulation->receiveData( buf, len );
    emit receivedData( QString::fromLatin1( buf, len ) );

    // After sending deferred text (e.g. cd command after SSH login), scroll
    // to bottom for several receive cycles so the response is visible.
    if (_scrollPendingCount > 0) {
        _scrollPendingCount--;
        for (auto *view : _views)
            view->scrollToEnd();
    }
}

void Session::sendTextOnceReady(const QString &text, const QString &promptChars)
{
    _pendingReadyText = text;

    // Parse comma-separated prompt tokens (e.g. "$, #, %, >, ]").
    // Each entry is trimmed, so "$,#,%,>" and "$, #, %, >" are equivalent.
    // Supports multi-character tokens (e.g. "→, ❯, myhost)").
    _promptTokens.clear();
    QString src = promptChars.isEmpty() ? QStringLiteral("$, #, %, >") : promptChars;
    const auto parts = src.split(QLatin1Char(','));
    for (const auto &part : parts) {
        QByteArray token = part.trimmed().toLatin1();
        if (!token.isEmpty())
            _promptTokens.append(token);
    }

    _waitingForPrompt = true;
    _promptBuffer.clear();
}

// Scans incoming PTY data for shell prompt tokens (comma-separated, configurable
// via sendTextOnceReady's promptChars parameter, default "$, #, %, >"). Checks
// if the trimmed line starts or ends with any token to handle various prompt
// styles. When a prompt is detected, sends the queued text and arms scroll.
void Session::_checkForPrompt(const char *buf, int len)
{
    if (!_waitingForPrompt) return;

    // Append new data, keeping only the last line
    _promptBuffer.append(buf, len);
    int lastNl = _promptBuffer.lastIndexOf('\n');
    if (lastNl >= 0)
        _promptBuffer = _promptBuffer.mid(lastNl + 1);

    // Strip ANSI escape sequences: ESC [ ... final_byte
    QByteArray clean;
    clean.reserve(_promptBuffer.size());
    int i = 0;
    while (i < _promptBuffer.size()) {
        char c = _promptBuffer.at(i);
        if (c == '\033') {
            i++;
            if (i < _promptBuffer.size() && _promptBuffer.at(i) == '[') {
                i++;
                while (i < _promptBuffer.size()) {
                    char p = _promptBuffer.at(i);
                    if (p >= 0x40 && p <= 0x7E) { i++; break; }
                    i++;
                }
            }
        } else if (c == '\r') {
            // Skip carriage returns
            i++;
        } else {
            clean.append(c);
            i++;
        }
    }

    // Trim trailing whitespace
    QByteArray trimmed = clean.trimmed();
    if (trimmed.isEmpty()) return;

    // Check if the cleaned line starts or ends with any configured prompt token
    bool matched = false;
    for (const auto &token : _promptTokens) {
        if (trimmed.startsWith(token) || trimmed.endsWith(token)) {
            matched = true;
            break;
        }
    }
    if (matched) {
        _waitingForPrompt = false;
        _promptBuffer.clear();
        sendText(_pendingReadyText);
        _pendingReadyText.clear();
        _scrollPendingCount = 5;
    }
}

QSize Session::size()
{
    return _emulation->imageSize();
}

void Session::setSize(const QSize & size)
{
    if ((size.width() <= 1) || (size.height() <= 1)) {
        return;
    }

    emit resizeRequest(size);
}
int Session::foregroundProcessId() const
{
    return _shellProcess->foregroundProcessGroup();
}

QString Session::foregroundProcessName()
{
    QString name;

    if (updateForegroundProcessInfo()) {
        bool ok = false;
        name = _foregroundProcessInfo->name(&ok);
        if (!ok)
            name.clear();
    }

    return name;
}

QString Session::foregroundProgram()
{
    if (!updateForegroundProcessInfo())
        return QString();
    bool ok = false;
    QString name = _foregroundProcessInfo->name(&ok);
    if (!ok)
        return QString();
    if (name.startsWith(QLatin1Char('-')))          // a login shell: "-zsh"
        name.remove(0, 1);
    if (name != QLatin1String("node") && name != QLatin1String("bun") &&
            name != QLatin1String("deno"))
        return name;
    // A script run by its interpreter: the script is the first argument that
    // is not one of the runner's own flags.
    const QVector<QString> args = _foregroundProcessInfo->arguments(&ok);
    if (!ok)
        return name;
    for (int i = 1; i < args.size(); ++i) {
        if (args.at(i).startsWith(QLatin1Char('-')))
            continue;
        return QFileInfo(args.at(i)).fileName();
    }
    return name;
}

// Returns a display label for the foreground process.
// For SSH, parses command-line arguments to return "user@host".
// For other processes, returns the plain process name.
QString Session::foregroundProcessLabel()
{
    if (updateForegroundProcessInfo()) {
        bool ok = false;
        QString name = _foregroundProcessInfo->name(&ok);
        if (ok && name == QLatin1String("ssh")) {
            SSHProcessInfo sshInfo(*_foregroundProcessInfo);
            QString host = sshInfo.host();
            if (!host.isEmpty()) {
                QString user = sshInfo.userName();
                if (!user.isEmpty())
                    return user + QLatin1Char('@') + host;
                return host;
            }
        }
        if (ok)
            return name;
    }
    return QString();
}

QString Session::currentDir()
{
    QString path;
    if (updateForegroundProcessInfo()) {
        bool ok = false;
        path= _foregroundProcessInfo->currentDir(&ok);
        if (!ok)
            path.clear();
    }
    return path;
}

QVariantMap Session::sshConnectionInfo()
{
    QVariantMap result;
    if (updateForegroundProcessInfo()) {
        bool ok = false;
        QString name = _foregroundProcessInfo->name(&ok);
        if (ok && name == QLatin1String("ssh")) {
            SSHProcessInfo sshInfo(*_foregroundProcessInfo);
            result["host"] = sshInfo.host();
            result["user"] = sshInfo.userName();
            result["port"] = sshInfo.port();
        }
    }
    return result;
}

bool Session::updateForegroundProcessInfo()
{
    Q_ASSERT(_shellProcess);

    const int foregroundPid = _shellProcess->foregroundProcessGroup();
    const bool pidChanged = (foregroundPid != _foregroundPid);
    if (pidChanged) {
        delete _foregroundProcessInfo;
        _foregroundProcessInfo = ProcessInfo::newInstance(foregroundPid);
        _foregroundPid = foregroundPid;
    }

    if (_foregroundProcessInfo) {
        // Time cache: the syscall block below (proc_name + 2x sysctl
        // KERN_PROCARGS2 + proc_pidinfo) is the expensive part. Skip it when it
        // ran <500ms ago for the same pid. A pid change forces a fresh read so a
        // new foreground process never shows stale info; the 500ms TTL bounds
        // staleness so currentDir() reflects a 'cd' promptly. The cached name /
        // shell flag below stay valid because the ProcessInfo object is reused.
        static const qint64 kForegroundInfoTtlMs = 500;
        const bool cacheValid = !pidChanged
                && _foregroundInfoTimer.isValid()
                && _foregroundInfoTimer.elapsed() < kForegroundInfoTtlMs;

        if (!cacheValid) {
            _foregroundProcessInfo->update();
            _foregroundInfoTimer.restart();
        }

        const bool valid = _foregroundProcessInfo->isValid();
        if (valid) {
            bool ok = false;
            const QString name = _foregroundProcessInfo->name(&ok);
            if (ok) {
                _lastKnownForegroundProcessName = name;
                _lastKnownForegroundWasInteractiveShell = isInteractiveShellProcess(name);
            }
        }
        return valid;
    } else {
        return false;
    }
}


int Session::processId() const
{
    return static_cast<int>(_shellProcess->processId());
}
int Session::getPtySlaveFd() const
{
    return ptySlaveFd;
}

void Session::setUsePersistentPty(bool persistent)
{
    if (_usePersistentPty == persistent)
        return;
    if (isRunning())
        return;

    _usePersistentPty = persistent;

    // Disconnect old Pty signals and destroy it
    _shellProcess->disconnect(this);
    _emulation->disconnect(_shellProcess);
    delete _shellProcess;

    // Create new Pty of the requested type
    if (persistent) {
        _shellProcess = new PersistentPty(this);
    } else {
        _shellProcess = new Pty();
    }
    ptySlaveFd = _shellProcess->slaveFd();
    _shellProcess->setUtf8Mode(true);
    _connectPtySignals();
}

QString Session::daemonSessionId() const
{
    auto *ppty = dynamic_cast<PersistentPty *>(_shellProcess);
    if (ppty)
        return QString::fromLatin1(ppty->sessionId());
    return QString();
}

qint64 Session::daemonCreatedAt() const
{
    auto *ppty = dynamic_cast<PersistentPty *>(_shellProcess);
    return ppty ? ppty->createdAt() : 0;
}

void Session::setRestoreCreatedAt(qint64 createdAt)
{
    auto *ppty = dynamic_cast<PersistentPty *>(_shellProcess);
    if (ppty)
        ppty->setPendingCreatedAt(createdAt);
}

bool Session::remoteOwnsSize() const
{
    auto *ppty = dynamic_cast<PersistentPty *>(_shellProcess);
    return ppty ? ppty->remoteOwnsSize() : false;
}

bool Session::remoteWatching() const
{
    auto *ppty = dynamic_cast<PersistentPty *>(_shellProcess);
    return ppty ? ppty->remoteWatching() : false;
}

QString Session::remoteControllerName() const
{
    auto *ppty = dynamic_cast<PersistentPty *>(_shellProcess);
    return ppty ? ppty->remoteControllerName() : QString();
}

QVector<PromptSource> Session::promptSources() const
{
    auto *ppty = dynamic_cast<PersistentPty *>(_shellProcess);
    return ppty ? ppty->promptSources() : QVector<PromptSource>();
}

void Session::restoreSessionControl()
{
    auto *ppty = dynamic_cast<PersistentPty *>(_shellProcess);
    if (ppty)
        ppty->restoreSessionControl();
}

int Session::attachToSession(const QString &sessionId)
{
    auto *ppty = dynamic_cast<PersistentPty *>(_shellProcess);
    if (!ppty)
        return -1;

    int result = ppty->attachToSession(sessionId.toLatin1());
    if (result < 0)
        return result;

    // NOTE: do NOT call _emulation->setImageSize() here. PersistentPty::
    // handleAttachOk() emits attachSizeAvailable BEFORE attachToSession()
    // returns, and the lambda connected above already applies the
    // formula-aware resize with pre-capture/post-snap of tracking views
    // and the MAX_REMOTE_DRIVEN_{ROWS,COLS} caps. A raw setImageSize here
    // would run outside that machinery, using the daemon's unclamped
    // remote rows/cols, reintroducing destructive column reflow and
    // history loss on wider remote sessions and bypassing the caps.
    // Since attachToSession() returns immediately after ATTACH_OK (not
    // after replay), a raw call here could also rewind the emulator to
    // raw daemon geometry before replay finishes.

    emit started();
    return 0;
}

// Magic prefix for cell-format on-disk scrollback. Mirrors the constant in
// app/scrollbackcrypto.cpp ("CRTPLUS_CELLS_V1") so we don't have to pull the
// app-side header into qmltermwidget.
static constexpr int kCellsMagicLen = 16;
static constexpr char kCellsMagic[kCellsMagicLen] =
    {'C','R','T','P','L','U','S','_','C','E','L','L','S','_','V','1'};

void Session::feedScrollback(const QByteArray &data, int rows, int cols)
{
    if (!_emulation || data.isEmpty())
        return;

    // A saved size below 2 is not a size. Layouts saved before the app persisted
    // the emulator's screen size recorded the display's initial, never-notified
    // 1x1 for every pane whose window had not been activated since launch, and
    // replaying at 1 column breaks every history row.
    const bool savedSizeValid = rows > 1 && cols > 1;

    // Cell-format dispatch: a magic prefix means the .enc carries pre-rendered
    // history rows, not raw VT bytes. Restore them directly into HistoryScroll
    // so they don't get re-parsed (and re-duplicated) by the fresh emulator.
    // See readRenderedRows() for the parser.
    if (data.size() >= kCellsMagicLen
        && std::memcmp(data.constData(), kCellsMagic, kCellsMagicLen) == 0) {
        // Set geometry first so HistoryScroll cell widths align with the cells
        // we're about to inject — restoration is faithful to the captured cols.
        // Without a usable saved size, the payload's own [4B rows][2B cols]
        // header says what width the cells were captured at; the height stays
        // the emulator's current one.
        if (savedSizeValid) {
            _emulation->setImageSize(rows, cols);
        } else if (data.size() >= kCellsMagicLen + 6) {
            const auto *hdr = reinterpret_cast<const uint8_t *>(data.constData()) + kCellsMagicLen;
            const int capturedCols = read_u16_le(hdr + 4);
            const int currentLines = _emulation->imageSize().height();
            if (capturedCols > 1 && currentLines > 1)
                _emulation->setImageSize(currentLines, capturedCols);
        }
        feedRenderedScrollback(data.mid(kCellsMagicLen));
        // No emulator replay path means no DA/DSR replies leaked, no pending
        // title queue, no daemon ring update needed (the ring is owned by the
        // freshly-CREATEd daemon session that the upcoming start() spawns).
        return;
    }

    // -- Legacy byte-stream path (one-time deprecation warning logged below) --
    static bool legacyWarned = false;
    if (!legacyWarned) {
        qWarning() << "Session::feedScrollback: restoring legacy byte-stream .enc; "
                      "the next save will use the cell format and this warning "
                      "will not repeat.";
        legacyWarned = true;
    }

    // Set geometry before replay so line wrapping matches the original terminal
    // size. A byte stream does not record its width, so without a usable saved
    // size the emulator keeps its current one.
    if (savedSizeValid)
        _emulation->setImageSize(rows, cols);

    // Toggle replay mode on PersistentPty so any terminal-query replies
    // generated by the emulator (DA, DSR, etc.) during replay are dropped
    // instead of being sent to the PTY as fake input. See
    // docs/da-response-leak-investigation.md.
    auto *ppty = dynamic_cast<PersistentPty *>(_shellProcess);
    if (ppty)
        ppty->beginScrollbackReplay();

    // Feed directly to emulation, bypassing onReceiveBlock() to avoid
    // _checkForPrompt side effects during scrollback restoration
    _emulation->receiveData(data.constData(), data.size());

    // Drop debounced OSC title updates queued during replay before clearing
    // the replay flag — otherwise the timer fires after the guard is gone.
    if (auto *vt = qobject_cast<Vt102Emulation *>(_emulation))
        vt->discardPendingTitleUpdates();

    if (ppty)
        ppty->endScrollbackReplay();

    // Also push into the PersistentPty ring so the next captureScrollback()
    // includes the restored history. Without this, repeated build-install
    // cycles lose history one hop at a time because the ring only ever
    // reflects what the fresh post-restore shell produced.
    if (ppty) {
        ppty->feedScrollback(data);
        // Stash the bytes on PersistentPty so the upcoming start() call
        // (triggered by QML via startShellProgram()) uses the
        // MSG_CREATE_WITH_SCROLLBACK variant. This pre-fills the new daemon
        // session's ring BEFORE the shell's fresh prompt is polled, so any
        // remote client that attaches afterwards sees the restored history
        // via send_replay().
        ppty->setPendingScrollback(data);
    }

    // If the replay ended with the cursor hidden (e.g. a TUI app sent
    // \e[?25l and was killed before it could send \e[?25h), explicitly
    // reassert cursor visibility so the restored terminal isn't left with
    // an invisible cursor.
    forceShowCursor();
}

void Session::forceShowCursor()
{
    // Thin wrapper used as a slot for PersistentPty::replayEnded: after the
    // daemon finishes replaying scrollback, unconditionally show the cursor
    // in case the replay stream ended mid-TUI with \e[?25l.
    handleCursorVisibility(true);
}

void Session::discardReplayTitles()
{
    if (auto *vt = qobject_cast<Vt102Emulation *>(_emulation))
        vt->discardPendingTitleUpdates();
}

void Session::handleCursorVisibility(bool visible)
{
    if (!_emulation)
        return;
    // Feed the DECTCEM sequence through the emulator's normal receive path
    // rather than calling setMode() directly. This keeps _currentModes,
    // cursorVisibilityChanged() signal emission, and the screen's dirty
    // tagging in lockstep — a future maintainer tempted to "simplify" this
    // to a direct setMode() call will reintroduce the bug where the QML
    // side isn't notified and the cursor stays hidden after restore.
    const char *seq = visible ? "\x1b[?25h" : "\x1b[?25l";
    _emulation->receiveData(seq, 6);
}

QByteArray Session::captureScrollback() const
{
    auto *ppty = dynamic_cast<PersistentPty *>(_shellProcess);
    if (ppty)
        return ppty->captureScrollback();
    return QByteArray();
}

QByteArray Session::captureScrollbackStatePayload() const
{
    Screen *screen = nullptr;
    for (TerminalDisplay *view : _views) {
        ScreenWindow *window = view ? view->screenWindow() : nullptr;
        if (window && window->screen()) {
            screen = window->screen();
            break;
        }
    }
    if (!screen)
        return QByteArray();

    const int rows = screen->getLines();
    const int cols = screen->getColumns();
    if (rows <= 0 || cols <= 0)
        return QByteArray();

    QByteArray payload(12, Qt::Uninitialized);
    uint8_t *p = reinterpret_cast<uint8_t *>(payload.data());
    write_u16_le(p,      static_cast<uint16_t>(qBound(0, screen->getCursorY(), rows - 1)));
    write_u16_le(p + 2,  static_cast<uint16_t>(qBound(0, screen->getCursorX(), cols - 1)));
    write_u16_le(p + 4,  static_cast<uint16_t>(qBound(0, screen->topMargin(), rows - 1)));
    write_u16_le(p + 6,  static_cast<uint16_t>(qBound(0, screen->bottomMargin(), rows - 1)));
    write_u16_le(p + 8,  static_cast<uint16_t>(rows));
    write_u16_le(p + 10, static_cast<uint16_t>(cols));
    return payload;
}

// ---------------------------------------------------------------------
// Rendered-scrollback serialization (MSG_PUSH_SCROLLBACK, PUSH_SCROLLBACK_RENDERED)
// ---------------------------------------------------------------------
//
// Pack a CharacterColor into wire format:
//   [1B kind][N bytes data]
// kind constants (COLOR_KIND_*) live in local_protocol.h.
//
// Konsole CharacterColor color spaces:
//   COLOR_SPACE_UNDEFINED -> COLOR_KIND_DEFAULT
//   COLOR_SPACE_DEFAULT   -> COLOR_KIND_DEFAULT  (default fg/bg cell — palette index 0/1, intensity in _v)
//   COLOR_SPACE_SYSTEM    -> COLOR_KIND_ANSI    with index = _u + (_v ? 8 : 0)
//   COLOR_SPACE_256       -> COLOR_KIND_PALETTE with index = _u
//   COLOR_SPACE_RGB       -> COLOR_KIND_RGB     with R=_u, G=_v, B=_w
static int writeCharacterColor(uint8_t *dst, const CharacterColor &color)
{
    // Reach into private members via an aliased layout: CharacterColor stores
    // _colorSpace, _u, _v, _w as four consecutive quint8s. We read them by
    // copying the raw bytes (4 bytes total).
    quint8 raw[4];
    static_assert(sizeof(CharacterColor) == 4, "CharacterColor must be 4 bytes");
    memcpy(raw, &color, 4);
    quint8 cs = raw[0];
    quint8 u  = raw[1];
    quint8 v  = raw[2];
    quint8 w  = raw[3];

    switch (cs) {
    case COLOR_SPACE_DEFAULT:
    case COLOR_SPACE_UNDEFINED:
        dst[0] = COLOR_KIND_DEFAULT;
        return 1;
    case COLOR_SPACE_SYSTEM: {
        dst[0] = COLOR_KIND_ANSI;
        dst[1] = static_cast<uint8_t>((u & 0x07) + (v ? 8 : 0));
        return 2;
    }
    case COLOR_SPACE_256:
        dst[0] = COLOR_KIND_PALETTE;
        dst[1] = u;
        return 2;
    case COLOR_SPACE_RGB:
        dst[0] = COLOR_KIND_RGB;
        dst[1] = u;
        dst[2] = v;
        dst[3] = w;
        return 4;
    default:
        dst[0] = COLOR_KIND_DEFAULT;
        return 1;
    }
}

// Map Konsole rendition (quint8) -> wire attrs byte (ATTR_* in local_protocol.h).
// Konsole stores rendition in 8 bits; RE_STRIKEOUT/RE_CONCEAL/RE_OVERLINE
// (bits 8/9/10) are unreachable and mapped to 0.
static uint8_t mapRendition(quint8 rend)
{
    uint8_t out = 0;
    if (rend & RE_BOLD)      out |= ATTR_BOLD;
    if (rend & RE_ITALIC)    out |= ATTR_ITALIC;
    if (rend & RE_UNDERLINE) out |= ATTR_UNDERLINE;
    if (rend & RE_REVERSE)   out |= ATTR_INVERSE;
    if (rend & RE_BLINK)     out |= ATTR_BLINK;
    if (rend & RE_FAINT)     out |= ATTR_DIM;
    return out;
}

// Resolve a Character to its Unicode codepoint, expanding RE_EXTENDED_CHAR
// hash refs to the BASE codepoint of the stored sequence (combining marks
// dropped — the wire format carries one codepoint per cell).
static uint32_t resolveCodepoint(const Character &c)
{
    if (c.rendition & RE_EXTENDED_CHAR) {
        ushort length = 0;
        uint *seq = ExtendedCharTable::instance.lookupExtendedChar(c.character, length);
        if (seq && length > 0)
            return static_cast<uint32_t>(seq[0]);
        return static_cast<uint32_t>(' ');
    }
    return static_cast<uint32_t>(c.character);
}

bool Session::isOnAlternateScreen() const
{
    return _emulation && _emulation->programAlternateScreen();
}

QByteArray Session::captureRenderedScrollback(int maxRows) const
{
    if (!_emulation)
        return QByteArray();

    Screen *screen = nullptr;
    for (TerminalDisplay *view : _views) {
        ScreenWindow *window = view ? view->screenWindow() : nullptr;
        if (window && window->screen()) {
            screen = window->screen();
            break;
        }
    }
    // ALTERNATE-SCREEN REDIRECT (fullscreen TUI: Claude's fullscreen mode,
    // vim, htop...). The loop above takes the view's CURRENT screen, which is
    // the alternate screen while such a program runs -- and the alternate
    // screen has no scrollback at all. The session's real history is sitting
    // untouched on the primary screen underneath.
    //
    // That made the capture inconsistent with the rest of this pipeline:
    // Emulation::notifyHistoryChangesIfAny already documents that "only the
    // primary screen's HistoryScroll is forwarded to remote clients", and it
    // raises historyAppended/historyRebuilt off _screen[0] -- but the SNAPSHOT
    // those signals trigger was reading whichever screen happened to be
    // current. A capture landing mid-TUI therefore shipped ZERO rows, and
    // because a SNAPSHOT REPLACES the client's history, it wiped the remote's
    // scrollback; the next capture on the primary screen restored it and the
    // one after that wiped it again. Field-measured on a 123-col session
    // alternating historyRows=0 (alt) / historyRows=8307 (primary) while the
    // remote client showed roughly one screen and "kept capping". The Mac
    // itself was unaffected -- it renders the primary screen's history
    // directly.
    //
    // Deliberately gated on the alternate screen: in a default session the
    // current screen IS _screen[0], so this branch never runs and that path is
    // byte-for-byte identical to before.
    if (_emulation->programAlternateScreen()) {
        if (Screen *primary = _emulation->primaryScreen())
            screen = primary;
    }

    if (!screen)
        return QByteArray();

    const int cols = screen->getColumns();

    // DEGENERATE GEOMETRY GUARD. Captures were running against a screen only ONE
    // column wide -- an emulator that has not been laid out yet. At that width a
    // newline scrolls a 1-cell row into history, so a burst of output manufactures
    // hundreds of blank rows, and a SNAPSHOT then REPLACES the client's history
    // with them. Measured: rows=118 blank=118 cols=1.
    //
    const auto rows = screen->getHistoryRows(maxRows);

    // NOTE: must emit a valid [4B row_count][2B cols] header even when there
    // are zero rows. Returning an empty QByteArray here causes the daemon to
    // forward only the [session_id][prefix] portion of the wire frame, which
    // is shorter than the remote decoder's minimum length check (header + body).
    // The client would then drop the SNAPSHOT as malformed and silently fall back to
    // any cached `.enc` bytes — which can contain pre-clear stale content,
    // resurrecting deleted history on reattach. Always encode the header.

    // Reserve a generous upper bound: header (6B) + per-row overhead (3B) +
    // per-cell upper bound (4 + 1 + 1 + 1 + 3 + 1 + 3 = 14B).
    QByteArray out;
    qsizetype reserve = 6;
    for (const auto &r : rows) {
        reserve += 3 + r.first.size() * 14;
    }
    out.reserve(reserve);

    // Byte budget: keep the serialized payload safely below the daemon's
    // MAX_MESSAGE_SIZE (16 MB) so the wrapping envelope + header still fit.
    // 14 MB leaves ~2 MB margin for protocol overhead.
    constexpr qsizetype BYTE_BUDGET = 14 * 1024 * 1024;

    auto appendU16 = [&](uint16_t v) {
        uint8_t buf[2];
        write_u16_le(buf, v);
        out.append(reinterpret_cast<const char *>(buf), 2);
    };
    auto appendU32 = [&](uint32_t v) {
        uint8_t buf[4];
        write_u32_le(buf, v);
        out.append(reinterpret_cast<const char *>(buf), 4);
    };

    // Reserve the row_count slot (patched later if we hit the budget).
    const qsizetype rowCountOffset = out.size();
    appendU32(static_cast<uint32_t>(rows.size()));
    appendU16(static_cast<uint16_t>(qBound(0, cols, 65535)));

    // We want the MOST RECENT rows preserved. rows[] is ordered oldest -> newest;
    // pre-walk from the end, summing per-row serialized sizes, to find the
    // earliest index whose suffix still fits the budget.
    const qsizetype headerSize = out.size(); // 6 bytes (row_count + cols)
    qsizetype budgetRemaining = BYTE_BUDGET - headerSize;
    int startIndex = rows.size();
    for (int i = rows.size() - 1; i >= 0; --i) {
        const qsizetype rowBytes = 3 + static_cast<qsizetype>(rows[i].first.size()) * 14;
        if (rowBytes > budgetRemaining) {
            // Edge case: a single row exceeds the remaining budget. If this is
            // the newest row and we have nothing yet, skip it (drop) and stop —
            // we cannot include it without busting the budget. Otherwise, stop
            // here and keep the suffix we have so far.
            break;
        }
        budgetRemaining -= rowBytes;
        startIndex = i;
    }

    uint32_t writtenRows = 0;
    for (int i = startIndex; i < rows.size(); ++i) {
        const auto &row = rows[i];
        const QVector<Character> &cells = row.first;
        const bool wrapped = row.second;
        appendU16(static_cast<uint16_t>(qBound(0, cells.size(), 65535)));
        uint8_t flags = wrapped ? 0x01 : 0x00;
        out.append(static_cast<char>(flags));

        for (int j = 0; j < cells.size(); ++j) {
            const Character &cell = cells[j];

            const uint32_t codepoint = resolveCodepoint(cell);
            appendU32(codepoint);

            out.append(static_cast<char>(mapRendition(cell.rendition)));

            // Wide-char detection:
            //   WIDE_LEADING : konsole_wcwidth(char) == 2
            //   WIDE_TRAILER : padding cell (character == 0) immediately after a wide
            uint8_t wflags = 0;
            if (!(cell.rendition & RE_EXTENDED_CHAR)) {
                if (cell.character != 0 && konsole_wcwidth(cell.character) == 2)
                    wflags |= WIDE_LEADING;
                if (cell.character == 0)
                    wflags |= WIDE_TRAILER;
            }
            out.append(static_cast<char>(wflags));

            uint8_t cbuf[4];
            int n = writeCharacterColor(cbuf, cell.foregroundColor);
            out.append(reinterpret_cast<const char *>(cbuf), n);
            n = writeCharacterColor(cbuf, cell.backgroundColor);
            out.append(reinterpret_cast<const char *>(cbuf), n);
        }
        ++writtenRows;
    }

    // Patch row_count if we dropped any rows due to the budget.
    if (writtenRows != static_cast<uint32_t>(rows.size())) {
        uint8_t buf[4];
        write_u32_le(buf, writtenRows);
        std::memcpy(out.data() + rowCountOffset, buf, 4);
    }


    return out;
}

QByteArray Session::captureActiveScreenSeed(uint64_t epoch,
                                            uint64_t sequence,
                                            uint64_t appliesAfterOutputSeq,
                                            bool blankRemoteOnlyRows) const
{
    Screen *screen = nullptr;
    ScreenWindow *sourceWindow = nullptr;
    int localViewRows = 0;
    for (TerminalDisplay *view : _views) {
        ScreenWindow *window = view ? view->screenWindow() : nullptr;
        if (window && window->screen()) {
            screen = window->screen();
            sourceWindow = window;
            localViewRows = view->lines();
            break;
        }
    }
    if (!screen)
        return QByteArray();

    // A TerminalDisplay that has not been laid out yet reports a degenerate line
    // count (observed: 1) — most reliably for the tab just opened, whose view has
    // no height when the initial attach seed is captured. Sanitise ONCE, here at
    // the point of read, so that EVERY consumer below sees "unknown" (0) rather
    // than a plausible-looking 1. Both consumers already gate on `> 0`, and both
    // destroy the seed when handed a 1: the viewport trim collapses seedRows to a
    // single row, and the hidden-row blanking wipes every row except the first.
    // Fixing them one at a time is how the second bug survived the first fix, so
    // the value itself is corrected at the source instead. No real working
    // terminal is a few rows tall, so this only ever rejects garbage.
    // A TerminalDisplay reports a degenerate line count (observed: 1) until it has
    // been laid out — and a BACKGROUND tab is never laid out, so for those it stays
    // 1 for the whole life of the tab. Treat an implausible height as "unknown" (0)
    // so neither consumer below acts on it: the trim would collapse seedRows to a
    // single row, and the hidden-row blanking would wipe every row but the first.
    //
    // No fallback height is available, and that was measured rather than assumed:
    // ScreenWindow::windowLines() reports 1 in exactly the same cases (it tracks the
    // same widget), and a per-Session cache of the last plausible value never fills
    // for a tab whose view is never laid out. Both were tried and both were dead, so
    // "unknown" is the honest answer — it ships the full screen, untrimmed and
    // unblanked, which is always safe even if it forgoes the viewport-mirroring
    // optimisation for background tabs.
    constexpr int kMinPlausibleViewRows = 4;
    if (localViewRows < kMinPlausibleViewRows)
        localViewRows = 0;

    const auto *ppty = dynamic_cast<const PersistentPty *>(_shellProcess);
    if (!ppty || ppty->sessionId().size() != static_cast<int>(SESSION_ID_LEN))
        return QByteArray();

    const int rows = screen->getLines();
    const int cols = screen->getColumns();
    if (rows <= 0 || cols <= 0)
        return QByteArray();

    const int activeScreenStart = screen->getHistLines();
    int firstScreenRow = 0;
    int seedRows = rows;
    // Initial remote attach should mirror the Mac's live-edge viewport, not
    // rows hidden above it by remote/local height mismatch. Otherwise the
    // remote client displays stale top rows that the Mac view has already
    // scrolled past.
    // `localViewRows == 0` means "no laid-out view to mirror" (see the sanitise
    // above): skip the trim and ship the full screen, which is always correct —
    // the trim is only an optimisation to hide rows the Mac has scrolled past.
    if (blankRemoteOnlyRows
        && !screen->isAlternateScreen()
        && sourceWindow
        && sourceWindow->trackOutput()
        && sourceWindow->atEndOfOutput()
        && localViewRows > 0
        && localViewRows < rows) {
        // Clamp the trim so the seed ALWAYS still covers the Mac's visible
        // viewport. The ceiling used to be `rows - 1`, which let a large
        // `currentLine() - activeScreenStart` collapse the seed to a SINGLE row
        // (firstScreenRow == rows-1 => seedRows == 1). A remote client applying
        // that 1-row, all-blank seed as its first seed of an attach ends up with
        // a permanently blank live screen — history present, nothing from the
        // last user message down, no prompt (field-confirmed on a remote
        // client: three consecutive attaches, every one `rows=1 allEmpty=1`,
        // still blank at t+6s, with the Ctrl+L repaint nudge suppressed under
        // authoritative scrollback so nothing could recover it).
        //
        // Dropping rows ABOVE the viewport is the whole intent here; cutting
        // into the viewport never is. `localViewRows` is in [1, rows-1] inside
        // this branch, so seedRows lands in [localViewRows, rows].
        const int maxFirstScreenRow = rows - localViewRows;
        firstScreenRow = qBound(0, sourceWindow->currentLine() - activeScreenStart,
                                maxFirstScreenRow);
        seedRows = rows - firstScreenRow;
    }

    QVector<Character> image(seedRows * cols);
    const int firstLine = activeScreenStart + firstScreenRow;
    screen->getImage(image.data(), image.size(), firstLine, firstLine + seedRows - 1);
    const bool blankHiddenRows = blankRemoteOnlyRows
        && !screen->isAlternateScreen()
        && localViewRows > 0
        && localViewRows < seedRows;
    const Character blankCell;

    QByteArray out;
    out.reserve(static_cast<int>(SESSION_ID_LEN + 8 + 8 + 8 + 2 + 2 + 2 + 2
                                 + seedRows * (2 + cols * 14)));
    out.append(ppty->sessionId());

    auto appendU16 = [&](uint16_t v) {
        uint8_t buf[2];
        write_u16_le(buf, v);
        out.append(reinterpret_cast<const char *>(buf), 2);
    };
    auto appendU32 = [&](uint32_t v) {
        uint8_t buf[4];
        write_u32_le(buf, v);
        out.append(reinterpret_cast<const char *>(buf), 4);
    };
    auto appendU64 = [&](uint64_t v) {
        uint8_t buf[8];
        write_u64_le(buf, v);
        out.append(reinterpret_cast<const char *>(buf), 8);
    };

    appendU64(epoch);
    appendU64(sequence);
    appendU64(appliesAfterOutputSeq);
    appendU16(static_cast<uint16_t>(qBound(0, seedRows, 65535)));
    appendU16(static_cast<uint16_t>(qBound(0, cols, 65535)));
    appendU16(static_cast<uint16_t>(qBound(0, screen->getCursorY() - firstScreenRow, seedRows - 1)));
    appendU16(static_cast<uint16_t>(qBound(0, screen->getCursorX(), cols - 1)));

    for (int i = 0; i < seedRows; ++i) {
        appendU16(static_cast<uint16_t>(qBound(0, cols, 65535)));
        const bool blankRow = blankHiddenRows && i >= localViewRows;
        for (int j = 0; j < cols; ++j) {
            const Character &cell = blankRow ? blankCell : image[i * cols + j];

            const uint32_t codepoint = resolveCodepoint(cell);
            appendU32(codepoint);

            out.append(static_cast<char>(mapRendition(cell.rendition)));

            // Wide-char detection:
            //   WIDE_LEADING : konsole_wcwidth(char) == 2
            //   WIDE_TRAILER : padding cell (character == 0) immediately after a wide
            uint8_t wflags = 0;
            if (!(cell.rendition & RE_EXTENDED_CHAR)) {
                if (cell.character != 0 && konsole_wcwidth(cell.character) == 2)
                    wflags |= WIDE_LEADING;
                if (cell.character == 0)
                    wflags |= WIDE_TRAILER;
            }
            out.append(static_cast<char>(wflags));

            uint8_t cbuf[4];
            int n = writeCharacterColor(cbuf, cell.foregroundColor);
            out.append(reinterpret_cast<const char *>(cbuf), n);
            n = writeCharacterColor(cbuf, cell.backgroundColor);
            out.append(reinterpret_cast<const char *>(cbuf), n);
        }
    }

    return out;
}

QByteArray Session::captureAppendedRows(int rowCount) const
{
    if (rowCount <= 0)
        return QByteArray();

    // captureRenderedScrollback(maxRows) already keeps the suffix of the
    // most recent rows — passing rowCount as maxRows yields exactly the
    // newly-appended rows when called from a historyAppended() handler
    // (which fires immediately after the rows are committed).
    //
    // The 14 MB byte-budget cap inside captureRenderedScrollback() applies
    // here too: a delta containing pathologically wide rows that would
    // exceed the budget gets clipped from the OLDEST end. The caller
    // (PersistentPty) treats a clipped delta as an over-budget condition
    // and demotes to a SNAPSHOT before sending.
    return captureRenderedScrollback(rowCount);
}

QString Session::getRecentPlainText(int maxLines) const
{
    // Extract the terminal's RENDERED conversation as plain UTF-8 text — the
    // CLEAN text the user actually sees on screen, with all escape codes,
    // colors and cursor motion already resolved by the emulator. This is used
    // by the Mac app to build a content fingerprint of a `claude` TUI session
    // and hand it to the daemon, which matches it against the local Claude
    // .jsonl transcripts to deterministically pick the right one (the daemon
    // only has a mangled byte-stream; the app has the rendered grid).
    //
    // writeToStream() decodes the CURRENT screen: for a fullscreen claude TUI
    // that is the ALT screen (histLines==0), so lines [0, getLines()) are the
    // visible conversation; for a normal shell session it is history followed
    // by the visible screen, and we take the most recent `maxLines` of that.
    if (!_emulation)
        return QString();

    const int total = _emulation->lineCount();
    if (total <= 0)
        return QString();

    int from = 0;
    if (maxLines > 0 && total > maxLines)
        from = total - maxLines;
    const int to = total - 1;

    QString text;
    {
        QTextStream stream(&text);
        PlainTextDecoder decoder;
        // Include trailing whitespace so each grid line is exactly `columns`
        // wide (matches the clickable-path extraction convention) — the
        // fingerprint normaliser collapses whitespace anyway, and keeping the
        // decoder consistent avoids index/grid surprises.
        decoder.setTrailingWhitespace(true);
        decoder.begin(&stream);
        _emulation->writeToStream(&decoder, from, to);
        decoder.end();
    }
    return text;
}

QByteArray Session::captureRenderedScrollbackForPersist() const
{
    // High row cap for on-disk persistence — captureRenderedScrollback's
    // own 14 MB byte budget is the actual limiter, this is just a safe
    // upper bound on row count for the loop.
    QByteArray cells = captureRenderedScrollback(/*maxRows=*/200000);
    if (cells.isEmpty())
        return QByteArray();

    QByteArray out;
    out.reserve(kCellsMagicLen + cells.size());
    out.append(kCellsMagic, kCellsMagicLen);
    out.append(cells);
    return out;
}

// Reads the rows of a captureRenderedScrollback() payload (no magic prefix),
// handing each to `row` as (cells, wrapped); stops at the first row cut short.
// Returns the width the rows were captured at. At least 6 bytes.
template <typename RowFn>
static uint16_t readRenderedRows(const QByteArray &cellPayload, RowFn &&row)
{
    const uint8_t *p = reinterpret_cast<const uint8_t *>(cellPayload.constData());
    const qsizetype total = cellPayload.size();

    const uint32_t rowCount = read_u32_le(p);
    const uint16_t capturedCols = read_u16_le(p + 4);
    qsizetype offset = 6;

    for (uint32_t r = 0; r < rowCount; ++r) {
        if (offset + 3 > total) {
            qWarning() << "readRenderedRows: truncated row header at row" << r;
            break;
        }
        const uint16_t cellCount = read_u16_le(p + offset);
        const uint8_t flags = p[offset + 2];
        const bool wrapped = (flags & 0x01) != 0;
        offset += 3;

        QVector<Character> cells;
        cells.reserve(cellCount);

        bool truncated = false;
        for (uint16_t c = 0; c < cellCount; ++c) {
            // Min cell footprint: 4 (codepoint) + 1 (attrs) + 1 (wide) + 1 + 1 = 8B
            if (offset + 8 > total) {
                qWarning() << "readRenderedRows: truncated cell on row" << r;
                truncated = true;
                break;
            }
            const uint32_t codepoint = read_u32_le(p + offset);
            const uint8_t attrs = p[offset + 4];
            const uint8_t wflags = p[offset + 5];
            offset += 6;

            // Foreground.
            const uint8_t fgKind = p[offset++];
            CharacterColor fg;
            switch (fgKind) {
            case COLOR_KIND_DEFAULT:
                fg = CharacterColor(COLOR_SPACE_DEFAULT, DEFAULT_FORE_COLOR);
                break;
            case COLOR_KIND_ANSI: {
                if (offset + 1 > total) { truncated = true; break; }
                const uint8_t idx = p[offset++];
                // ANSI 0..15: low 3 bits index, bit 3 is the "intense" flag
                // mapped to COLOR_SPACE_SYSTEM via the ((bright<<3) | base) encoding.
                fg = CharacterColor(COLOR_SPACE_SYSTEM,
                                    (idx & 0x07) | ((idx & 0x08) ? 0x08 : 0));
                break;
            }
            case COLOR_KIND_PALETTE: {
                if (offset + 1 > total) { truncated = true; break; }
                fg = CharacterColor(COLOR_SPACE_256, p[offset++]);
                break;
            }
            case COLOR_KIND_RGB: {
                if (offset + 3 > total) { truncated = true; break; }
                const int rgb = (int(p[offset]) << 16)
                              | (int(p[offset + 1]) << 8)
                              | int(p[offset + 2]);
                offset += 3;
                fg = CharacterColor(COLOR_SPACE_RGB, rgb);
                break;
            }
            default:
                qWarning() << "readRenderedRows: unknown fg kind" << fgKind;
                truncated = true;
                break;
            }
            if (truncated) break;

            // Background.
            if (offset + 1 > total) { truncated = true; break; }
            const uint8_t bgKind = p[offset++];
            CharacterColor bg;
            switch (bgKind) {
            case COLOR_KIND_DEFAULT:
                bg = CharacterColor(COLOR_SPACE_DEFAULT, DEFAULT_BACK_COLOR);
                break;
            case COLOR_KIND_ANSI: {
                if (offset + 1 > total) { truncated = true; break; }
                const uint8_t idx = p[offset++];
                bg = CharacterColor(COLOR_SPACE_SYSTEM,
                                    (idx & 0x07) | ((idx & 0x08) ? 0x08 : 0));
                break;
            }
            case COLOR_KIND_PALETTE: {
                if (offset + 1 > total) { truncated = true; break; }
                bg = CharacterColor(COLOR_SPACE_256, p[offset++]);
                break;
            }
            case COLOR_KIND_RGB: {
                if (offset + 3 > total) { truncated = true; break; }
                const int rgb = (int(p[offset]) << 16)
                              | (int(p[offset + 1]) << 8)
                              | int(p[offset + 2]);
                offset += 3;
                bg = CharacterColor(COLOR_SPACE_RGB, rgb);
                break;
            }
            default:
                qWarning() << "readRenderedRows: unknown bg kind" << bgKind;
                truncated = true;
                break;
            }
            if (truncated) break;

            // Map wire attrs -> Konsole rendition bits (inverse of mapRendition()).
            quint8 rend = 0;
            if (attrs & ATTR_BOLD)      rend |= RE_BOLD;
            if (attrs & ATTR_ITALIC)    rend |= RE_ITALIC;
            if (attrs & ATTR_UNDERLINE) rend |= RE_UNDERLINE;
            if (attrs & ATTR_INVERSE)   rend |= RE_REVERSE;
            if (attrs & ATTR_BLINK)     rend |= RE_BLINK;
            if (attrs & ATTR_DIM)       rend |= RE_FAINT;
            // ATTR_STRIKETHROUGH / ATTR_HIDDEN — no Konsole bit available.

            // Wide trailers carry codepoint=0; the emulator stores them as
            // character==0 too, so this round-trips unchanged. Drop the
            // wflags byte itself: WIDE_LEADING is implied by konsole_wcwidth()
            // when the next renderer asks, and WIDE_TRAILER is implied by the
            // following 0-codepoint cell.
            Q_UNUSED(wflags);

            const quint16 ch = static_cast<quint16>(codepoint <= 0xFFFF ? codepoint : '?');
            cells.append(Character(ch, fg, bg, rend));
        }

        if (truncated)
            break;

        row(cells, wrapped);
    }

    return capturedCols;
}

void Session::feedRenderedScrollback(const QByteArray &cellPayload)
{
    if (!_emulation)
        return;
    if (cellPayload.size() < 6) {
        qWarning() << "Session::feedRenderedScrollback: payload too short ("
                   << cellPayload.size() << ")";
        return;
    }

    Screen *screen = nullptr;
    for (TerminalDisplay *view : _views) {
        ScreenWindow *window = view ? view->screenWindow() : nullptr;
        if (window && window->screen()) {
            screen = window->screen();
            break;
        }
    }
    if (!screen) {
        qWarning() << "Session::feedRenderedScrollback: no Screen available";
        return;
    }

    int restoredRows = 0;
    int restoredCells = 0;
    const uint16_t capturedCols = readRenderedRows(
        cellPayload, [&](const QVector<Character> &cells, bool wrapped) {
            screen->appendHistoricalCells(cells, wrapped);
            ++restoredRows;
            restoredCells += int(cells.size());
        });

    qWarning() << "Session::feedRenderedScrollback: restored"
               << restoredRows << "rows /" << restoredCells
               << "cells (capturedCols=" << capturedCols << ")";

    // Refresh attached views so the new HistoryScroll rows show up in the
    // scrollbar / scrollback viewport. notifyOutputChanged is the standard
    // pull-from-screen entry point used by Emulation::showBulk on bulk
    // timers; calling it here is the equivalent for our injected rows.
    for (TerminalDisplay *view : _views) {
        ScreenWindow *window = view ? view->screenWindow() : nullptr;
        if (window)
            window->notifyOutputChanged();
    }
}

void Session::keepOlderScrollback(const QByteArray &data)
{
    // Only cell rows can be laid against the replay's: a legacy byte .enc
    // is left out.
    if (data.size() < kCellsMagicLen + 6
        || memcmp(data.constData(), kCellsMagic, kCellsMagicLen) != 0)
        return;
    _olderScrollback = data.mid(kCellsMagicLen);
    if (!_isReplayingScrollback())
        putOlderScrollback();
}

void Session::putOlderScrollback()
{
    if (_olderScrollback.isEmpty() || !_emulation)
        return;
    const QByteArray payload = std::exchange(_olderScrollback, QByteArray());
    QVector<QPair<QVector<Character>, bool>> rows;
    const int savedColumns = readRenderedRows(payload, [&rows](const QVector<Character> &cells, bool wrapped) {
        rows.append(qMakePair(cells, wrapped));
    });
    _emulation->keepOlderHistory(rows, savedColumns);
}

bool Session::scrollbackDirty() const
{
    auto *ppty = dynamic_cast<PersistentPty *>(_shellProcess);
    return ppty && ppty->scrollbackDirty() && !ppty->isReplaying();
}

void Session::clearScrollbackDirty()
{
    auto *ppty = dynamic_cast<PersistentPty *>(_shellProcess);
    if (ppty)
        ppty->clearScrollbackDirty();
}

SessionGroup::SessionGroup()
        : _masterMode(0)
{
}
SessionGroup::~SessionGroup()
{
    // disconnect all
    connectAll(false);
}
int SessionGroup::masterMode() const
{
    return _masterMode;
}
QList<Session *> SessionGroup::sessions() const
{
    return _sessions.keys();
}
bool SessionGroup::masterStatus(Session * session) const
{
    return _sessions[session];
}

void SessionGroup::addSession(Session * session)
{
    _sessions.insert(session,false);

    QListIterator<Session *> masterIter(masters());

    while ( masterIter.hasNext() ) {
        connectPair(masterIter.next(),session);
    }
}
void SessionGroup::removeSession(Session * session)
{
    setMasterStatus(session,false);

    QListIterator<Session *> masterIter(masters());

    while ( masterIter.hasNext() ) {
        disconnectPair(masterIter.next(),session);
    }

    _sessions.remove(session);
}
void SessionGroup::setMasterMode(int mode)
{
    _masterMode = mode;

    connectAll(false);
    connectAll(true);
}
QList<Session *> SessionGroup::masters() const
{
    return _sessions.keys(true);
}
void SessionGroup::connectAll(bool connect)
{
    QListIterator<Session *> masterIter(masters());

    while ( masterIter.hasNext() ) {
        Session * master = masterIter.next();

        QListIterator<Session *> otherIter(_sessions.keys());
        while ( otherIter.hasNext() ) {
            Session * other = otherIter.next();

            if ( other != master ) {
                if ( connect ) {
                    connectPair(master,other);
                } else {
                    disconnectPair(master,other);
                }
            }
        }
    }
}
void SessionGroup::setMasterStatus(Session * session, bool master)
{
    bool wasMaster = _sessions[session];
    _sessions[session] = master;

    if (wasMaster == master) {
        return;
    }

    QListIterator<Session *> iter(_sessions.keys());
    while (iter.hasNext()) {
        Session * other = iter.next();

        if (other != session) {
            if (master) {
                connectPair(session, other);
            } else {
                disconnectPair(session, other);
            }
        }
    }
}

void SessionGroup::connectPair(Session * master , Session * other) const
{
//    qDebug() << k_funcinfo;

    if ( _masterMode & CopyInputToAll ) {
        qDebug() << "Connection session " << master->nameTitle() << "to" << other->nameTitle();

        connect( master->emulation() , SIGNAL(sendData(const char *,int)) , other->emulation() ,
                 SLOT(sendString(const char *,int)) );
    }
}
void SessionGroup::disconnectPair(Session * master , Session * other) const
{
//    qDebug() << k_funcinfo;

    if ( _masterMode & CopyInputToAll ) {
        qDebug() << "Disconnecting session " << master->nameTitle() << "from" << other->nameTitle();

        disconnect( master->emulation() , SIGNAL(sendData(const char *,int)) , other->emulation() ,
                    SLOT(sendString(const char *,int)) );
    }
}

//#include "moc_Session.cpp"
