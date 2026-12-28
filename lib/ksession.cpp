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

// Own
#include "ksession.h"
#include "diagnostic_file.h"
#include "TerminalDisplay.h"
#include "DaemonClient.h"
#include "CharacterColor.h"

// Qt
#include <QApplication>
#include <QFile>
#include <QGuiApplication>
#include <QPointer>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QTimer>
#include <QDir>        // auto-answer audit-log path resolution
#include <QDateTime>   // auto-answer audit-log timestamps
#include <QElapsedTimer>   // the trust answer's clock
#include <climits>         // INT_MAX, questionAsked's indent

// Konsole
#include "KeyboardTranslator.h"
#include "HistorySearch.h"
#include "Emulation.h"
#include "AutoAnswerDetector.h"
#include "prompt_block.h"   // question_on_screen, for an acknowledging read

// macOS unified log — the "APP-AA would-fire" diagnostic goes here at DEFAULT
// level so it PERSISTS and is retrievable later via `log show` / Console.app
// (same rationale as the daemon's LOG_WARN would-fire), while the "APP-AA"
// prefix keeps it greppable in any sink.
#include <os/log.h>

static QString resolveFontSourcePath(const QString &fontSource)
{
    if (fontSource.startsWith(QStringLiteral("qrc:")))
        return fontSource.mid(3);  // "qrc:/foo" -> ":/foo"
    if (fontSource.startsWith(QStringLiteral(":/")) || fontSource.startsWith(QStringLiteral("/")))
        return fontSource;
    return QStringLiteral(":/") + fontSource;
}

// The switch for Claude Code's folder-trust answer (Konsole::setAutoAnswerClaudeTrust,
// KSession::runClaudeTrustScan), process-global like the MCP one; and every
// session, for switching it on to have each look at its screen.
static bool &aaClaudeTrust()
{
    static bool on = false;
    return on;
}

static QSet<KSession *> &aaTrustSessions()
{
    static QSet<KSession *> sessions;
    return sessions;
}

// The trust answer's clock (Konsole::ClaudeTrustState): milliseconds on a
// monotonic clock, so a change of the wall clock cannot stretch or shrink its
// windows; never 0, which stands for none there.
static qint64 aaTrustClockMs()
{
    static const QElapsedTimer clock = [] {
        QElapsedTimer t;
        t.start();
        return t;
    }();
    return clock.elapsed() + 1;
}

KSession::KSession(QObject *parent) :
    QObject(parent), m_session(createSession(""))
{
    connect(m_session, SIGNAL(started()), this, SIGNAL(started()));
    connect(m_session, SIGNAL(finished()), this, SLOT(sessionFinished()));
    connect(m_session, SIGNAL(titleChanged()), this, SIGNAL(titleChanged()));
    connect(m_session, SIGNAL(bellRequest(QString)), this, SIGNAL(bellRequest(QString)));
    connect(m_session, SIGNAL(stateChanged(int)), this, SLOT(onStateChanged(int)));
    connect(m_session, &Session::cursorChanged, this,
        [this](Konsole::Emulation::KeyboardCursorShape shape, bool blinking) {
            emit cursorShapeRequest(static_cast<int>(shape), blinking);
        });
    connect(m_session, &Session::cursorVisibilityChanged, this,
        [this](bool visible) {
            emit cursorVisibilityRequest(visible);
        });
    connect(m_session, &Konsole::Session::sessionIdChanged, this, &KSession::sessionIdChanged);

    // Publish runtime state (currently the alternate-screen flag) to remote
    // clients. A client that ATTACHES while a fullscreen TUI already holds the
    // screen never saw the \e[?1049h, so it cannot infer this by parsing the
    // output stream the way it does for everything else. The daemon stores the
    // last value we send and replays it on attach.
    //
    // Sent on every transition, and once when the session id first appears so
    // the daemon holds a correct value even for a session that never toggles
    // after connecting.
    if (m_session && m_session->emulation()) {
        connect(m_session->emulation(), &Konsole::Emulation::programAlternateScreenChanged,
                this, [this](bool) { sendSessionRuntimeState(); });
    }

    // Claude Code's folder-trust question, answered in every tab while its switch
    // is on (runClaudeTrustScan): looked for once output settles, held off by the
    // person's keys here. Connected whatever the switch says: with it off, a block
    // of output costs one test of it, and a key one clock read.
    aaTrustSessions().insert(this);
    if (m_session && m_session->emulation()) {
        connect(m_session->emulation(), &Konsole::Emulation::outputChanged, this, [this]() {
            if (!aaClaudeTrust())
                return;
            m_trust.fgRetries = 0;
            lookForClaudeTrust();
        });
        // Input sent from this Mac (keys, and lines the app types for the
        // person); auto-answer's sendTextSynthetic does not emit it.
        connect(m_session->emulation(), &Konsole::Emulation::outputFromKeypressEvent, this, [this]() {
            m_trustTypedMs = aaTrustClockMs();
        });
    }
    connect(m_session, &Konsole::Session::sessionIdChanged, this, [this]() {
        // Distinguish a REPLACEMENT from a reattach. On daemon disconnect
        // PersistentPty emits finished(-2), Session::done() re-runs, and a NEW
        // daemon session is created while this pane and KSession survive. Without
        // this, the old attention flag would be republished under the new uuid --
        // a fresh shell inheriting an unread badge it never earned.
        const QString uuid = m_session ? m_session->daemonSessionId() : QString();
        const auto announce = qScopeGuard([this] { _announceNoteKnown(); });
        // What the daemon said was for the previous id.
        if (uuid != m_lastPublishedSessionId) _forgetNoteAnswers();
        QString replacedId;
        if (!uuid.isEmpty() && !m_lastPublishedSessionId.isEmpty() &&
                uuid != m_lastPublishedSessionId) {
            m_attentionFlagged = false;
            // The cached note belongs to the OLD uuid. Drop it, or this pane
            // would show a previous session's note against a new shell.
            replacedId = m_lastPublishedSessionId;
            m_note.clear();
            m_windowNote.clear();
            m_noteRevision = 0;
            m_windowNoteRevision = 0;
            emit noteChanged();
            emit windowNoteChanged();
            emit sessionReplaced();
        }
        if (!uuid.isEmpty())
            m_lastPublishedSessionId = uuid;
        sendSessionRuntimeState();
        // The pane survived, so from the user's point of view this IS the same
        // tab -- its note has to come with it. Nothing else covers this path:
        // the restore wiring in QML only arms itself when an explicit reattach
        // fails, and Session::done()'s auto-restart never goes through it.
        if (!replacedId.isEmpty() && !uuid.isEmpty())
            migrateNote(replacedId);
        if (!uuid.isEmpty()) {
            fetchNote(false);
            fetchNote(true);
        }
    });
    // M5: the ASYNC reconnect path never emits sessionIdChanged, and
    // sendSessionRuntimeState() returns early while disconnected -- so a badge
    // raised or cleared during an outage would never reach the daemon, and the
    // daemon's retained flags stay tagged with the old producer generation.
    // Republishing here restores both the value and its freshness.
    connect(m_session, &Konsole::Session::sessionReattached,
            this, [this]() {
                sendSessionRuntimeState();
                // Notes are not in the attach reply, and the daemon's snapshot
                // rides the rich session list the Mac never requests. Without an
                // explicit fetch a reattached pane shows a blank note over a
                // session that has one.
                fetchNote(false);
                fetchNote(true);
            });
    connect(m_session, &Konsole::Session::fontDataRequested, this, &KSession::fontDataRequested);
    connect(m_session, &Konsole::Session::remoteControlChanged, this,
        [this](bool, const QString &) {
            emit remoteControlChanged();
        });
    connect(m_session, &Konsole::Session::promptSourcesChanged, this, &KSession::promptSourcesChanged);

    // Route profile select requests from daemon to the matching KSession
    auto *dc = Konsole::DaemonClient::instance();
    connect(dc, &Konsole::DaemonClient::profileSelectRequested, this,
        [this](const QString &sessionId, int profileIndex, quint32 listVersion) {
            if (!m_session) return;
            QString myId = m_session->daemonSessionId();
            if (!myId.isEmpty() && myId == sessionId)
                emit profileSelectRequested(profileIndex, static_cast<int>(listVersion));
        });

    // notesSupported depends on the CONNECTION and the negotiated capability,
    // neither of which changes when a note does -- so it needs its own notify or
    // a QML binding stays stuck on the value it had at construction.
    connect(dc, &Konsole::DaemonClient::connected, this, [this]() {
        // Asked again on this connection: a reattach fetches both notes.
        _forgetNoteAnswers();
        emit notesSupportedChanged();
        // A fresh connection can mean a fresh daemon, which is the only thing
        // that clears a store that refused writes. The single place a stalled
        // lineage gets another chance in-process.
        if (!m_pendingMigrationFrom.isEmpty()) _sendNoteMigration();
        _announceNoteKnown();
    });
    connect(dc, &Konsole::DaemonClient::disconnected, this, [this]() {
        _forgetNoteAnswers();
        const auto announce = qScopeGuard([this] { _announceNoteKnown(); });
        emit notesSupportedChanged();
        // These answers are never coming. Say so NOW, exactly, instead of
        // leaving the UI to time out and guess: it is holding drafts.
        if (!m_noteWriteRequests.isEmpty()) {
            QVariantList abandoned;
            for (quint32 id : m_noteWriteRequests) abandoned.append(id);
            m_noteWriteRequests.clear();
            emit noteWritesAbandoned(abandoned);
        }
        if (!m_migrationRequests.isEmpty()) {
            // The lineage is KEPT; the connected() handler resends it.
            m_migrationRequests.clear();
        }
    });

    // Route note state (our own answers, and pushes from other clients)
    connect(dc, &Konsole::DaemonClient::sessionNoteReceived, this,
        [this](const QString &sessionId, quint8 scope, quint8 status,
               quint32 revision, const QString &text, quint32 requestId) {
            if (!m_session) return;
            // A tab note is the app's, by tab id; a tab id can equal a session
            // id (a tab restored from state saved before tabs had ids is named
            // after its focused pane).
            if (scope == NOTE_SCOPE_TAB) return;
            const QString myId = m_session->daemonSessionId();
            if (myId.isEmpty() || myId != sessionId) return;
            const auto announce = qScopeGuard([this] { _announceNoteKnown(); });

            const bool windowScope = (scope == NOTE_SCOPE_WINDOW);
            // Store the value even on a CONFLICT or a size/text refusal: it IS
            // the daemon's current value, which is what lets an editor rebase
            // without asking again. The statuses that never resolved to a note
            // (NOT_FOUND, BAD_REQUEST, UNSUPPORTED) carry a placeholder empty
            // text at revision 0 instead -- adopting that would silently blank a
            // perfectly good note in the editor.
            if (note_status_has_value(status)) {
                if (windowScope) {
                    m_windowNoteAnswered = true;
                    if (m_windowNote != text || m_windowNoteRevision != revision) {
                        m_windowNote = text;
                        m_windowNoteRevision = revision;
                        emit windowNoteChanged();
                    }
                } else {
                    m_noteAnswered = true;
                    if (m_note != text || m_noteRevision != revision) {
                        m_note = text;
                        m_noteRevision = revision;
                        emit noteChanged();
                    }
                }
            }

            // requestId 0 is an unsolicited push -- somebody else's change. It
            // matches nothing outstanding, so it can never retire one of our
            // drafts or one of our migrations. That is the whole point of it.
            if (requestId == 0) return;

            // Whatever it says: NOT_FOUND means the daemon has no such session,
            // so no note is coming.
            if (!windowScope && m_noteFetchRequests.remove(requestId))
                m_noteAnswered = true;

            if (m_migrationRequests.remove(requestId)) {
                if (status == NOTE_MIGRATED) {
                    // Retired only when EVERY source has been acknowledged: the
                    // store keeps the highest revision among them, so the chain
                    // as a whole is what lands the newest note.
                    if (m_migrationRequests.isEmpty()) {
                        m_pendingMigrationFrom.clear();
                        if (m_migrationRetryTimer) m_migrationRetryTimer->stop();
                        emit noteMigrationFinished(true);
                    }
                } else {
                    // Any refusal fails the whole chain. The sources are KEPT so
                    // the app can persist them and try again later.
                    m_migrationRequests.clear();
                    _scheduleNoteMigrationRetry();
                }
                return;
            }

            if (m_noteWriteRequests.remove(requestId)) {
                if (status == NOTE_OK)
                    emit noteAccepted(static_cast<int>(requestId), windowScope, sessionId);
                else
                    emit noteRejected(static_cast<int>(requestId), static_cast<int>(status),
                                      windowScope, text, sessionId);
            }
        });

    // Route incoming session meta (tab/window renames from remote clients)
    connect(dc, &Konsole::DaemonClient::sessionMetaReceived, this,
        [this](const QString &sessionId, const QString &customTitle, const QString &customWindowTitle) {
            if (!m_session) return;
            QString myId = m_session->daemonSessionId();
            if (!myId.isEmpty() && myId == sessionId)
                emit sessionMetaReceived(customTitle, customWindowTitle);
        });

    // Route a remote pane rename to the owning session.
    connect(dc, &Konsole::DaemonClient::paneRenameRequested, this,
        [this](const QString &sessionId, const QString &name) {
            if (!m_session) return;
            QString myId = m_session->daemonSessionId();
            if (!myId.isEmpty() && myId == sessionId)
                emit paneRenameRequested(name);
        });

    // Route a remote tab-reorder request to the owning session.
    connect(dc, &Konsole::DaemonClient::sessionTabPositionReceived, this,
        [this](const QString &sessionId, quint32 windowId, quint16 tabIndex) {
            Q_UNUSED(windowId);
            if (!m_session) return;
            QString myId = m_session->daemonSessionId();
            if (!myId.isEmpty() && myId == sessionId)
                emit tabPositionRequested(static_cast<int>(tabIndex));
        });

    // Route the daemon's transcript fingerprint request to the owning session.
    // The daemon (which only has a mangled byte-stream) asks the Mac (which has
    // the clean rendered grid) for a content fingerprint of a claude session so
    // it can deterministically match the right local .jsonl transcript. We build
    // and send the fingerprint here, fully in C++ — no QML round-trip needed.
    connect(dc, &Konsole::DaemonClient::transcriptFingerprintRequested, this,
        [this](const QString &sessionId) {
            if (!m_session) return;
            QString myId = m_session->daemonSessionId();
            if (!myId.isEmpty() && myId == sessionId)
                sendTranscriptFingerprint();
        });

    // A helper (an AI tool in another tab) asked to read what this session shows.
    // Answered right here, synchronously: rendering the text is quick and runs
    // no event loop, so nothing can change the screen halfway through -- nor
    // between the question check and the badge clear of an acknowledging read.
    connect(dc, &Konsole::DaemonClient::tabReadRequested, this,
        [this, dc](quint32 requestId, const QString &sessionId, int historyLines, bool acknowledge) {
            if (!m_session || !m_session->emulation()) return;
            const QString myId = m_session->daemonSessionId();
            if (myId.isEmpty() || myId != sessionId) return;

            QStringList lines;
            int screenStart = 0, cursorRow = -1, cursorCol = -1;
            m_session->emulation()->readableText(historyLines, lines, screenStart,
                                                 cursorRow, cursorCol);

            // Stay within the answer's size by leaving out the OLDEST history
            // first: the screen is what the caller asked about.
            QList<QByteArray> encoded;
            encoded.reserve(lines.size());
            qsizetype total = 0;
            for (const QString &line : lines) {
                encoded.append(line.toUtf8());
                total += encoded.last().size() + 1;
            }
            int from = 0;
            while (total > static_cast<qsizetype>(TAB_READ_MAX_TEXT) && from < screenStart) {
                total -= encoded.at(from).size() + 1;
                ++from;
            }
            QByteArray text;
            text.reserve(total);
            for (int i = from; i < encoded.size(); ++i) {
                if (i > from) text.append('\n');
                text.append(encoded.at(i));
            }
            // Only a screen larger than the whole limit gets here. Keep its end,
            // starting on a character boundary so the text stays valid UTF-8.
            if (text.size() > static_cast<qsizetype>(TAB_READ_MAX_TEXT)) {
                text = text.right(static_cast<qsizetype>(TAB_READ_MAX_TEXT));
                qsizetype skip = 0;
                while (skip < text.size() && (static_cast<uchar>(text.at(skip)) & 0xC0) == 0x80)
                    ++skip;
                text.remove(0, skip);
            }

            // The tab's owner also acknowledges its attention: cleared as when the
            // person looks at the tab, unless the screen just read -- all of it,
            // without the history -- holds a question, which stays the person's.
            quint8 status = TAB_READ_OK;
            if (acknowledge) {
                const std::string screen = lines.mid(screenStart).join(QLatin1Char('\n')).toStdString();
                // question_on_screen alone: find_prompt also takes an AI's own output
                // for a list ("● Bash(...)" over its "⎿ ..." result), which kept the
                // badge for good on an idle screen; every recorded real question
                // passes question_on_screen.
                if (question_on_screen(screen)) {
                    status = TAB_READ_QUESTION;
                } else {
                    emit attentionAcknowledged();
                    status = m_attentionFlagged ? TAB_READ_OK : TAB_READ_ACKNOWLEDGED;
                }
            }

            const auto cursor = [](int v) {
                return v < 0 ? TAB_READ_NO_CURSOR : static_cast<quint16>(v);
            };
            dc->sendTabReadResponse(requestId, status,
                                    static_cast<quint16>(screenStart - from),
                                    cursor(cursorRow), cursor(cursorCol), text);
        });

    // Route the daemon's per-session auto-answer policy push to the owning
    // session. Another client (local menu or a remote client) toggled the
    // policy, or the daemon delivered the current value on attach. Apply it to
    // the local detector immediately (setAutoAnswerEnabled arms/disarms it) and
    // notify QML. We deliberately do NOT call sendAutoAnswerPolicy here — the
    // daemon is the source of this value; echoing it back would loop.
    connect(dc, &Konsole::DaemonClient::autoAnswerPolicyReceived, this,
        [this](const QString &sessionId, bool enabled) {
            if (!m_session) return;
            QString myId = m_session->daemonSessionId();
            if (!myId.isEmpty() && myId == sessionId) {
                setAutoAnswerEnabled(enabled);
                emit autoAnswerPolicyPushed(enabled);
            }
        });

    // Per-session armed phrase subset. Same self-filter as every session-scoped
    // signal above -- there is no uuid->KSession registry. We deliberately do NOT
    // send anything back here; the daemon is the source of this value.
    connect(dc, &Konsole::DaemonClient::autoAnswerSessionPhrasesReceived, this,
        [this](const QString &sessionId, quint32 listVersion, const QStringList &ids) {
            if (!m_session) return;
            QString myId = m_session->daemonSessionId();
            if (!myId.isEmpty() && myId == sessionId)
                emit autoAnswerSessionPhrasesPushed(static_cast<int>(listVersion), ids);
        });
}

KSession::~KSession()
{
    aaTrustSessions().remove(this);
    if (m_session) {
        // Do NOT call m_session->close() here — the PersistentPty destructor
        // sends DETACH, allowing daemon sessions to survive for reattachment.
        // Explicit close (DESTROY) is done via closeSession() for user actions.
        m_session->disconnect();
        delete m_session;
    }
}

void KSession::setTitle(QString name)
{
    m_session->setTitle(Session::NameRole, name);
}


QString KSession::sessionId() const
{
    return m_session->daemonSessionId();
}

bool KSession::persistentSession() const
{
    return _persistentSession;
}

void KSession::setPersistentSession(bool persistent)
{
    if (_persistentSession == persistent)
        return;
    _persistentSession = persistent;
    if (m_session && !m_session->isRunning()) {
        m_session->setUsePersistentPty(persistent);
    }
}

Konsole::Session *KSession::createSession(QString name)
{
    Session *session = new Session(_persistentSession);

    session->setTitle(Session::NameRole, name);

    /* Thats a freaking bad idea!!!!
     * /bin/bash is not there on every system
     * better set it to the current $SHELL
     * Maybe you can also make a list available and then let the widget-owner decide what to use.
     * By setting it to $SHELL right away we actually make the first filecheck obsolete.
     * But as iam not sure if you want to do anything else ill just let both checks in and set this to $SHELL anyway.
     */

    //cool-old-term: There is another check in the code. Not sure if useful.

    const QByteArray envshell = qgetenv("SHELL");
    const QString shellProg = envshell.isEmpty() ? QStringLiteral("/bin/bash") : QString::fromUtf8(envshell);
    m_shellProgram = shellProg;
    session->setProgram(shellProg);

    setenv("TERM", "xterm", 1);

    //session->setProgram();

    QStringList args("");
    m_shellArgs = args;
    session->setArguments(args);
    session->setAutoClose(true);

    session->setFlowControlEnabled(true);
    // Effectively unlimited scrollback: 1,000,000 lines.
    // Hard requirement: terminal history must not be capped during a
    // session — only the user-issued `clear` command (CSI 3 J) may wipe
    // scrollback. The limit itself costs nothing: HistoryScrollBuffer's
    // table and its lines' cells grow as lines are appended, the table by
    // sizeof(QVector<Character>) (24 B) a line. We deliberately do NOT use
    // HistoryTypeFile here: HistoryScrollFile does not implement
    // replaceAllLines() and would silently break the column-resize reflow
    // path in Screen::resizeImage(). 1M lines is more than any interactive
    // session will realistically produce — a TUI emitting full-screen
    // redraws at 60 fps for an entire workday is on the order of 5M cells,
    // not lines, and most output never reaches scrollback because TUIs
    // run on the alt screen (HistoryScrollNone, no scrollback at all).
    session->setHistoryType(HistoryTypeBuffer(1000000));

    session->setDarkBackground(true);

    session->setKeyBindings("");

    return session;
}

/////////////////////////////////////////////////////////////////////////////////////
/////////////////////////////////////////////////////////////////////////////////////


int  KSession::getRandomSeed()
{
    return m_session->sessionId() * 31;
}

void  KSession::addView(Konsole::TerminalDisplay *display)
{
    m_session->addView(display);
}

void KSession::removeView(Konsole::TerminalDisplay *display)
{
    m_session->removeView(display);
}

void KSession::sessionFinished()
{
    emit finished();
}

void KSession::selectionChanged(bool textSelected)
{
    Q_UNUSED(textSelected)
}

void KSession::startShellProgram()
{
    if ( m_session->isRunning() ) {
        return;
    }

    m_session->run();
}

bool KSession::sendSignal(int signal)
{
    if ( !m_session->isRunning() ) {
        return false;
    }

    return m_session->sendSignal(signal);
}

int KSession::getShellPID()
{
    return m_session->processId();
}

void KSession::changeDir(const QString &dir)
{
    /*
       this is a very hackish way of trying to determine if the shell is in
       the foreground before attempting to change the directory.  It may not
       be portable to anything other than Linux.
    */
    QString strCmd;
    strCmd.setNum(getShellPID());
    strCmd.prepend("ps -j ");
    strCmd.append(" | tail -1 | awk '{ print $5 }' | grep -q \\+");
    int retval = system(strCmd.toStdString().c_str());

    if (!retval) {
        QString cmd = "cd " + dir + "\n";
        sendText(cmd);
    }
}

void KSession::setEnvironment(const QStringList &environment)
{
    m_session->setEnvironment(environment);
}


void KSession::setShellProgram(const QString &progname)
{
    m_shellProgram = progname;
    m_session->setProgram(progname);
}

void KSession::setInitialWorkingDirectory(const QString &dir)
{
    if ( _initialWorkingDirectory != dir ) {
        _initialWorkingDirectory = dir;
        m_session->setInitialWorkingDirectory(dir);
        emit initialWorkingDirectoryChanged();
}   }

QString KSession::getInitialWorkingDirectory()
{
    return _initialWorkingDirectory;
}

QString KSession::getShellProgram() const
{
    return m_shellProgram;
}

QStringList KSession::getShellProgramArgs() const
{
    return m_shellArgs;
}

void KSession::setArgs(const QStringList &args)
{
    m_shellArgs = args;
    m_session->setArguments(args);
}

void KSession::setHistorySize(int lines)
{
    if ( historySize() != lines ) {
        if (lines < 0)
            m_session->setHistoryType(HistoryTypeFile());
        else
            m_session->setHistoryType(HistoryTypeBuffer(lines));
        emit historySizeChanged();
    }
}

int KSession::historySize() const
{
    if ( m_session->historyType().isUnlimited() ) {
        return -1;
    } else {
        return m_session->historyType().maximumLineCount();
    }
}

QString KSession::getHistory() const
{
    QString history;
    QTextStream historyStream(&history);
    PlainTextDecoder historyDecoder;

    historyDecoder.begin(&historyStream);
    m_session->emulation()->writeToStream(&historyDecoder);
    historyDecoder.end();

    return history;
}

void KSession::sendText(QString text)
{
    m_session->sendText(text);
}

void KSession::sendKey(int, int, int) const
{
    //TODO implement or remove this function.
//    Qt::KeyboardModifier kbm = Qt::KeyboardModifier(mod);

//    QKeyEvent qkey(QEvent::KeyPress, key, kbm);

//    while (rep > 0){
//        m_session->sendKey(&qkey);
//        --rep;
    //    }
}

void KSession::clearScreen()
{
    m_session->emulation()->clearEntireScreen();
}

void KSession::search(const QString &regexp, int startLine, int startColumn, bool forwards)
{
    HistorySearch *history = new HistorySearch(QPointer<Emulation>(m_session->emulation()),
                                               QRegularExpression(regexp),
                                               forwards,
                                               startColumn,
                                               startLine,
                                               this);
    connect( history, SIGNAL(matchFound(int,int,int,int)), this, SIGNAL(matchFound(int,int,int,int)));
    connect( history, SIGNAL(noMatchFound()), this, SIGNAL(noMatchFound()));
    history->search();
}

void KSession::setFlowControlEnabled(bool enabled)
{
    m_session->setFlowControlEnabled(enabled);
}

bool KSession::flowControlEnabled()
{
    return m_session->flowControlEnabled();
}

void KSession::setKeyBindings(const QString &kb)
{
    m_session->setKeyBindings(kb);
    emit changedKeyBindings(kb);
}

QString KSession::getKeyBindings()
{
   return m_session->keyBindings();
}

QStringList KSession::availableKeyBindings()
{
    return KeyboardTranslatorManager::instance()->allTranslators();
}

QString KSession::keyBindings()
{
    return m_session->keyBindings();
}

QString KSession::getTitle()
{
    return m_session->userTitle();
}

bool KSession::hasActiveProcess() const
{
    return m_session->processId() != m_session->foregroundProcessId();
}

QString KSession::foregroundProcessName()
{
    return m_session->foregroundProcessName();
}

QString KSession::foregroundProcessLabel()
{
    return m_session->foregroundProcessLabel();
}

int KSession::foregroundProcessGroup() const
{
    return m_session ? m_session->foregroundProcessId() : 0;
}

bool KSession::shouldDeferResize(int lines, int columns)
{
    return m_session && m_session->shouldDeferResize(lines, columns);
}

QString KSession::currentDir()
{
    return m_session->currentDir();
}

QVariantMap KSession::sshConnectionInfo()
{
    return m_session->sshConnectionInfo();
}

void KSession::sendTextOnceReady(const QString &text, const QString &promptChars)
{
    m_session->sendTextOnceReady(text, promptChars);
}

void KSession::closeSession()
{
    if (m_session)
        m_session->close();
}

int KSession::attachToSession(const QString &uuid)
{
    if (!m_session || m_session->isRunning())
        return -1;
    return m_session->attachToSession(uuid);
}

void KSession::onStateChanged(int state)
{
    // NOTIFYACTIVITY = 2 (defined in Emulation.h)
    if (state == 2)
        emit activity();
}

void KSession::sendColorScheme(const QColor &fontColor, const QColor &backgroundColor, const QColor &frameColor, qreal chromaColor, qreal brightness, qreal bloom, bool preserveAnsiColors)
{
    if (!m_session)
        return;

    QString uuid = m_session->daemonSessionId();
    if (uuid.isEmpty())
        return;

    auto *dc = Konsole::DaemonClient::instance();
    if (!dc->isConnected())
        return;

    // Get the color table from the first view (needed for ANSI colors)
    const Konsole::ColorEntry *table = nullptr;
    QList<Konsole::TerminalDisplay *> views = m_session->views();
    if (!views.isEmpty())
        table = views.first()->colorTable();
    const Konsole::ColorEntry *sourceTable = table ? table : Konsole::base_color_table;

    // Protocol: fg(RGBA) + bg(RGBA) + 256 ANSI colors(256*RGBA) + frame(RGBA) = COLOR_SCHEME_SIZE bytes
    QByteArray colorData;
    colorData.resize(static_cast<int>(COLOR_SCHEME_SIZE));
    auto *p = reinterpret_cast<uint8_t *>(colorData.data());

    // Screen brightness: replicates Utils.lint(0.5, 1.5, brightness) from
    // ShaderTerminal.qml → screen_brightness = 0.5 + brightness (clamped).
    const qreal screenBrightness = 0.5 + qBound(0.0, brightness, 1.0);

    const qreal bloomVal = qBound(0.0, bloom, 1.0);

    auto clamp01 = [](qreal v) -> qreal { return qBound(0.0, v, 1.0); };

    auto writeRGBA = [](uint8_t *dst, const QColor &c) {
        dst[0] = static_cast<uint8_t>(c.red());
        dst[1] = static_cast<uint8_t>(c.green());
        dst[2] = static_cast<uint8_t>(c.blue());
        dst[3] = static_cast<uint8_t>(c.alpha());
    };

    // Base colors:
    //   - Foreground: when a valid profile Font color is supplied we transmit it
    //     as the default foreground. For native-color (preserveAnsiColors)
    //     profiles the QML binds defaultForegroundColorEnabled to preserveAnsiColors
    //     and defaultForegroundColor to fontColor, so the Font color IS the local
    //     default-foreground override — sending it here keeps the remote client's
    //     uncolored (default-fg) text matching the Mac view. (For CRT profiles
    //     fontColor was already used, so this is a no-op there.) We deliberately do
    //     NOT read sourceTable[0]: that color-table default-fore entry can lag the
    //     local override at send time and would ship the raw scheme grey.
    //   - Background: the processed profile background, which is also the local
    //     default-background override of native-color profiles.
    QColor fg = fontColor.isValid() ? fontColor
                                    : (preserveAnsiColors ? sourceTable[0].color
                                                          : QColor(255, 255, 255, 255));
    QColor bg = backgroundColor.isValid() ? backgroundColor
                                          : (preserveAnsiColors ? sourceTable[1].color : QColor(0, 0, 0, 255));
    writeRGBA(p, fg);

    writeRGBA(p + 4, bg);

    // Shader tint parameters (from ProfileSettings computed colors)
    const qreal fgR = fg.redF(), fgG = fg.greenF(), fgB = fg.blueF();
    const qreal bgR = bg.redF(), bgG = bg.greenF(), bgB = bg.blueF();
    const qreal chroma = qBound(0.0, chromaColor, 1.0);
    const bool hasChroma = chroma > 0.0;

    // Replicates convertWithChroma from terminal_dynamic.frag to preserve
    // the profile's color theme (green phosphor, amber, blue, etc.).
    // Contrast enforcement is handled on the client side.
    auto tintColor = [&](const QColor &raw) -> QColor {
        const qreal rr = raw.redF();
        const qreal rg = raw.greenF();
        const qreal rb = raw.blueF();
        const qreal grey = 0.21 * rr + 0.72 * rg + 0.04 * rb;

        qreal outR, outG, outB;
        if (hasChroma) {
            const qreal denom = qMax(grey, 0.0001);
            const qreal fcR = fgR * (1.0 - chroma) + (rr * fgR / denom) * chroma;
            const qreal fcG = fgG * (1.0 - chroma) + (rg * fgG / denom) * chroma;
            const qreal fcB = fgB * (1.0 - chroma) + (rb * fgB / denom) * chroma;
            outR = bgR * (1.0 - grey) + fcR * grey;
            outG = bgG * (1.0 - grey) + fcG * grey;
            outB = bgB * (1.0 - grey) + fcB * grey;
        } else {
            outR = bgR * (1.0 - grey) + fgR * grey;
            outG = bgG * (1.0 - grey) + fgG * grey;
            outB = bgB * (1.0 - grey) + fgB * grey;
        }

        // Bloom brightness + screen brightness. The /bloomScale division is
        // intentionally skipped: the client has no bloom glow shader to compensate
        // for the dimming, so we keep the undivided value for brighter colors.
        outR = clamp01((outR + qMin(outR * bloomVal, 0.5)) * screenBrightness);
        outG = clamp01((outG + qMin(outG * bloomVal, 0.5)) * screenBrightness);
        outB = clamp01((outB + qMin(outB * bloomVal, 0.5)) * screenBrightness);

        return QColor::fromRgbF(outR, outG, outB);
    };

    // 256 ANSI colors. CRT profiles send the profile-tinted palette. Native-color
    // profiles send raw palette colors so remote clients match the Mac view.
    uint8_t *ansi = p + 8;
    auto writePaletteColor = [&](int paletteIndex, const QColor &raw) {
        const QColor color = preserveAnsiColors ? raw : tintColor(raw);
        ansi[paletteIndex * 4 + 0] = static_cast<uint8_t>(color.red());
        ansi[paletteIndex * 4 + 1] = static_cast<uint8_t>(color.green());
        ansi[paletteIndex * 4 + 2] = static_cast<uint8_t>(color.blue());
        ansi[paletteIndex * 4 + 3] = 255;
    };

    // ANSI 0-15 → konsole color table. Normal colors 0-7 live at table[i+2];
    // bright colors 0-7 live in the intense block at table[i+2+BASE_COLORS]
    // (table layout = INTENSITIES blocks of BASE_COLORS: [fore][back][8 colors]).
    for (int i = 0; i < 16; i++) {
        const int tableIdx = (i < 8) ? (i + 2)
                                     : ((i - 8) + 2 + BASE_COLORS);
        writePaletteColor(i, sourceTable[tableIdx].color);
    }

    // Colors 16-231: 6x6x6 color cube
    for (int i = 16; i < 232; i++) {
        int idx = i - 16;
        int r = idx / 36;
        int g = (idx % 36) / 6;
        int b = idx % 6;
        writePaletteColor(i, QColor(r ? r * 40 + 55 : 0,
                                    g ? g * 40 + 55 : 0,
                                    b ? b * 40 + 55 : 0));
    }

    // Colors 232-255: grayscale ramp
    for (int i = 232; i < 256; i++) {
        const int v = (i - 232) * 10 + 8;
        writePaletteColor(i, QColor(v, v, v));
    }

    // Frame color (last 4 bytes) — used by remote clients for UI tinting
    uint8_t *frame = p + COLOR_SCHEME_SIZE - 4;
    QColor fc = frameColor.isValid() ? frameColor : QColor(255, 255, 255, 255);
    writeRGBA(frame, fc);

    dc->sendColorScheme(uuid.toLatin1(), colorData);
}

void KSession::sendFontInfo(const QString &fontName, float baseWidth,
                            float fontWidth, float lineSpacing,
                            bool lowResolutionFont, int pixelSize,
                            bool preserveAnsiColors)
{
    if (!m_session)
        return;

    QString uuid = m_session->daemonSessionId();
    if (uuid.isEmpty())
        return;

    auto *dc = Konsole::DaemonClient::instance();
    if (!dc->isConnected())
        return;

    // Compute effective width (baseWidth * fontWidth)
    float effectiveWidth = baseWidth * fontWidth;

    uint16_t pxSize = static_cast<uint16_t>(pixelSize);

    // Build font data (WITHOUT session_id — DaemonClient prepends it,
    // same pattern as sendColorScheme)
    QByteArray fontData;

    // fontName (length-prefixed UTF-8)
    QByteArray nameBytes = fontName.toUtf8();
    uint16_t nameLen = static_cast<uint16_t>(nameBytes.size());
    fontData.append(reinterpret_cast<const char*>(&nameLen), 2);
    fontData.append(nameBytes);

    // effectiveWidth (float32 LE)
    fontData.append(reinterpret_cast<const char*>(&effectiveWidth), 4);

    // lineSpacing (float32 LE)
    fontData.append(reinterpret_cast<const char*>(&lineSpacing), 4);

    // lowResolutionFont (uint8)
    uint8_t lowResByte = lowResolutionFont ? 1 : 0;
    fontData.append(reinterpret_cast<const char*>(&lowResByte), 1);

    // pixelSize (uint16 LE)
    fontData.append(reinterpret_cast<const char*>(&pxSize), 2);

    // preserveAnsiColors (uint8), optional for older clients.
    uint8_t preserveByte = preserveAnsiColors ? 1 : 0;
    fontData.append(reinterpret_cast<const char*>(&preserveByte), 1);

    dc->sendFontInfo(uuid.toLatin1(), fontData);
}

void KSession::sendFontData(const QString &fontName, const QString &fontSource)
{
    if (!m_session) {
        return;
    }

    QString uuid = m_session->daemonSessionId();
    if (uuid.isEmpty()) {
        return;
    }

    auto *dc = Konsole::DaemonClient::instance();
    if (!dc->isConnected()) {
        return;
    }

    const QString filePath = resolveFontSourcePath(fontSource);

    QFile file(filePath);
    if (!file.exists() || !file.open(QIODevice::ReadOnly)) {
        return;
    }

    QByteArray fileBytes = file.readAll();
    file.close();
    if (fileBytes.isEmpty())
        return;

    // Build payload: [2B fontName_len LE][fontName UTF-8][4B font_data_len LE][font_data bytes]
    QByteArray nameBytes = fontName.toUtf8();
    uint16_t nameLen = static_cast<uint16_t>(nameBytes.size());
    uint32_t dataLen = static_cast<uint32_t>(fileBytes.size());

    QByteArray payload;
    payload.reserve(2 + nameBytes.size() + 4 + fileBytes.size());
    payload.append(reinterpret_cast<const char*>(&nameLen), 2);
    payload.append(nameBytes);
    payload.append(reinterpret_cast<const char*>(&dataLen), 4);
    payload.append(fileBytes);

    // Total wire size: HEADER_SIZE + SESSION_ID_LEN + payload.
    // Guard against exceeding MAX_MESSAGE_SIZE which would corrupt the
    // daemon connection (the daemon rejects oversized messages and clears
    // the receive buffer, breaking all subsequent protocol framing).
    uint32_t wirePayload = static_cast<uint32_t>(SESSION_ID_LEN) +
                           static_cast<uint32_t>(payload.size());
    if (wirePayload > MAX_MESSAGE_SIZE) {
        qWarning() << "KSession::sendFontData: font" << fontName
                   << "is too large (" << fileBytes.size()
                   << "bytes), skipping";
        return;
    }

    dc->sendFontData(uuid.toLatin1(), payload);
}

// -------------------------------------------------------------------
// CRC32 (ISO 3309 / ITU-T V.42 polynomial 0xEDB88320)
// -------------------------------------------------------------------

static const uint32_t *crc32_table()
{
    static uint32_t table[256];
    static bool built = false;
    if (!built) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++)
                c = (c & 1) ? (c >> 1) ^ 0xEDB88320 : c >> 1;
            table[i] = c;
        }
        built = true;
    }
    return table;
}

static uint32_t crc32_for_bytes(const char *data, size_t len)
{
    const uint32_t *table = crc32_table();
    uint32_t crc = 0xFFFFFFFF;
    for (size_t i = 0; i < len; i++)
        crc = table[(crc ^ static_cast<uint8_t>(data[i])) & 0xFF] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFF;
}

void KSession::sendFontHash(const QString &fontName, const QString &fontSource)
{
    if (!m_session)
        return;

    QString uuid = m_session->daemonSessionId();
    if (uuid.isEmpty())
        return;

    auto *dc = Konsole::DaemonClient::instance();
    if (!dc->isConnected())
        return;

    const QString filePath = resolveFontSourcePath(fontSource);

    QFile file(filePath);
    if (!file.exists() || !file.open(QIODevice::ReadOnly))
        return;

    QByteArray fileBytes = file.readAll();
    file.close();
    if (fileBytes.isEmpty())
        return;

    uint32_t crc = crc32_for_bytes(fileBytes.constData(), static_cast<size_t>(fileBytes.size()));

    // Build payload: [2B fontName_len LE][fontName UTF-8][4B crc32 LE]
    QByteArray nameBytes = fontName.toUtf8();
    uint16_t nameLen = static_cast<uint16_t>(nameBytes.size());

    QByteArray payload;
    payload.reserve(2 + nameBytes.size() + 4);
    payload.append(reinterpret_cast<const char*>(&nameLen), 2);
    payload.append(nameBytes);
    uint8_t crcBuf[4];
    write_u32_le(crcBuf, crc);
    payload.append(reinterpret_cast<const char*>(crcBuf), 4);

    dc->sendFontHash(uuid.toLatin1(), payload);
}

void KSession::sendCursorSettings(int cursorShape, bool blinkingCursor,
                                  const QString &cursorCharacter,
                                  bool cursorColorValid, const QColor &cursorColor)
{
    if (!m_session)
        return;

    QString uuid = m_session->daemonSessionId();
    if (uuid.isEmpty())
        return;

    auto *dc = Konsole::DaemonClient::instance();
    if (!dc->isConnected())
        return;

    // Build cursor data:
    //   [1B cursor_shape][1B blinking][2B char_len][char UTF-8]
    //   [1B cursor_color_valid][1B R][1B G][1B B]   <-- optional, appended last
    //
    // The 4-byte cursor-color block is appended at the END so older clients
    // that stop parsing after the character bytes are unaffected (same pattern
    // as the optional preserveAnsiColors byte on the font-info message).
    // cursor_color_valid == 0 means "fall back to the default-foreground
    // color"; the RGB bytes are still present (set to 0) but ignored.
    QByteArray cursorData;
    cursorData.append(static_cast<char>(cursorShape & 0xFF));
    cursorData.append(blinkingCursor ? char(1) : char(0));

    QByteArray charBytes = cursorCharacter.toUtf8();
    uint16_t charLen = static_cast<uint16_t>(charBytes.size());
    cursorData.append(reinterpret_cast<const char*>(&charLen), 2);
    cursorData.append(charBytes);

    // Optional trailing cursor color (RGB) + validity flag.
    const bool haveColor = cursorColorValid && cursorColor.isValid();
    cursorData.append(haveColor ? char(1) : char(0));
    cursorData.append(static_cast<char>(haveColor ? cursorColor.red()   : 0));
    cursorData.append(static_cast<char>(haveColor ? cursorColor.green() : 0));
    cursorData.append(static_cast<char>(haveColor ? cursorColor.blue()  : 0));

    dc->sendCursorSettings(uuid.toLatin1(), cursorData);
}

void KSession::sendCursorVisibility(bool visible)
{
    if (!m_session)
        return;

    QString uuid = m_session->daemonSessionId();
    if (uuid.isEmpty())
        return;

    auto *dc = Konsole::DaemonClient::instance();
    if (!dc->isConnected())
        return;

    QByteArray visData;
    visData.append(visible ? char(1) : char(0));
    dc->sendCursorVisibility(uuid.toLatin1(), visData);
}

void KSession::sendSessionRuntimeState()
{
    if (!m_session)
        return;
    const QString uuid = m_session->daemonSessionId();
    if (uuid.isEmpty())
        return;
    auto *dc = Konsole::DaemonClient::instance();
    if (!dc->isConnected())
        return;

    // The byte is ABSOLUTE, not a delta: every live bit must be ORed in on every
    // send, or publishing one of them silently clears the other on the client.
    quint8 flags = 0;
    if (m_session->isOnAlternateScreen())
        flags |= RUNTIME_FLAG_ALT_SCREEN;
    if (m_attentionFlagged)
        flags |= RUNTIME_FLAG_ATTENTION;
    dc->sendSessionRuntimeState(uuid.toLatin1(), flags);
}

bool KSession::notesSupported() const
{
    auto *dc = Konsole::DaemonClient::instance();
    return dc && dc->isConnected() && (dc->negotiatedCapabilities() & CAP_SESSION_NOTE);
}

quint32 KSession::_nextNoteRequestId()
{
    // Never 0: that is the wire's "unsolicited push" marker.
    if (m_nextNoteRequestId == 0) m_nextNoteRequestId = 1;
    return m_nextNoteRequestId++;
}

quint32 KSession::_sendNote(quint8 op, bool windowScope, quint32 expectedRev, const QString &text)
{
    if (!m_session) return 0;
    const QByteArray uuid = m_session->daemonSessionId().toLatin1();
    if (uuid.isEmpty()) return 0;
    auto *dc = Konsole::DaemonClient::instance();
    if (!dc) return 0;
    const quint32 requestId = _nextNoteRequestId();
    if (!dc->sendSessionNote(uuid, op,
                             windowScope ? NOTE_SCOPE_WINDOW : NOTE_SCOPE_SESSION,
                             expectedRev, text, requestId))
        return 0;
    return requestId;
}

uint KSession::setNote(bool windowScope, const QString &text, uint expectedRevision)
{
    // The DRAFT's revision, supplied by the caller. Using m_noteRevision here
    // instead would defeat the whole check: a push landing while the user typed
    // would move it forward, and this write would then be accepted against a
    // value the draft never saw.
    const quint32 requestId = _sendNote(NOTE_OP_SET, windowScope,
                                        static_cast<quint32>(expectedRevision), text);
    if (requestId != 0)
        m_noteWriteRequests.insert(requestId);
    return requestId;
}

bool KSession::noteKnown() const
{
    if (!notesSupported() || !m_session || m_session->daemonSessionId().isEmpty()) return true;
    return m_noteAnswered && m_migrationRequests.isEmpty() &&
           !(m_migrationRetryTimer && m_migrationRetryTimer->isActive());
}

bool KSession::windowNoteKnown() const
{
    if (!notesSupported() || !m_session || m_session->daemonSessionId().isEmpty()) return true;
    return m_windowNoteAnswered;
}

void KSession::_forgetNoteAnswers()
{
    m_noteAnswered = false;
    m_windowNoteAnswered = false;
    m_noteFetchRequests.clear();
}

void KSession::_announceNoteKnown()
{
    const bool known = noteKnown(), windowKnown = windowNoteKnown();
    if (known == m_noteKnownAnnounced && windowKnown == m_windowNoteKnownAnnounced) return;
    m_noteKnownAnnounced = known;
    m_windowNoteKnownAnnounced = windowKnown;
    emit noteKnownChanged();
}

void KSession::fetchNote(bool windowScope)
{
    const quint32 requestId = _sendNote(NOTE_OP_GET, windowScope, NOTE_REV_ANY, QString());
    if (requestId != 0 && !windowScope) m_noteFetchRequests.insert(requestId);
}

void KSession::deleteNote(bool windowScope)
{
    _sendNote(NOTE_OP_DELETE, windowScope, NOTE_REV_ANY, QString());
}

void KSession::migrateNote(const QString &fromSessionId)
{
    if (fromSessionId.isEmpty()) return;
    // Accepts one id or the comma-separated list this class produces, because
    // pendingNoteMigrationFrom() is persisted with the split tree and comes back
    // through here verbatim. Treating "A,B" as a single id would send one bogus
    // request, get NOTE_BAD_REQUEST, and drop both sources.
    const QString mine = m_session ? m_session->daemonSessionId() : QString();
    const QStringList sources = fromSessionId.split(QLatin1Char(','), Qt::SkipEmptyParts);
    bool added = false;
    for (const QString &src : sources) {
        const QString trimmed = src.trimmed();
        if (trimmed.isEmpty() || trimmed == mine) continue;   // nothing to move
        // APPEND, never replace. An unresolved A stays because the record is
        // still under it; a later B joins it because B may have acquired a note
        // of its own while A was stalled. The store keeps whichever revision is
        // higher, so replaying them oldest-first lands on the newest note.
        if (m_pendingMigrationFrom.contains(trimmed)) continue;
        m_pendingMigrationFrom.append(trimmed);
        added = true;
    }
    if (!added) return;
    m_migrationAttempts = 0;
    _sendNoteMigration();
}

/// Lives HERE rather than in QML because there are two entry points -- the
/// restore path arms itself in QML through _pendingNoteMigrationFrom, but
/// Session::done()'s in-place restart calls migrateNote() straight from this
/// class and never sets it.
void KSession::_sendNoteMigration()
{
    if (m_pendingMigrationFrom.isEmpty()) return;
    if (!m_session) return;
    const QByteArray uuid = m_session->daemonSessionId().toLatin1();
    if (uuid.isEmpty()) return;
    const auto announce = qScopeGuard([this] { _announceNoteKnown(); });
    if (m_migrationRetryTimer) m_migrationRetryTimer->stop();
    auto *dc = Konsole::DaemonClient::instance();
    // Not an attempt: nothing was sent. The connected() handler resends.
    if (!dc || !dc->isConnected() ||
            !(dc->negotiatedCapabilities() & CAP_SESSION_NOTE))
        return;

    // Every source, oldest first, in one burst, each with its OWN request id.
    // The answers are then attributable one for one -- no settle window, no
    // counting, no inferring completion from silence.
    m_migrationRequests.clear();
    for (const QString &from : m_pendingMigrationFrom) {
        const quint32 requestId = _nextNoteRequestId();
        if (dc->sendSessionNote(uuid, NOTE_OP_MIGRATE, NOTE_SCOPE_SESSION,
                                NOTE_REV_ANY, from, requestId))
            m_migrationRequests.insert(requestId);
    }
    // Nothing went out after all: leave the lineage armed for the next resend.
    if (m_migrationRequests.isEmpty()) { _scheduleNoteMigrationRetry(); return; }
    // Charged only here, where bytes actually left: a retry that fires while
    // disconnected sends nothing and must not spend the budget.
    ++m_migrationAttempts;
}

/// A bounded retry, for the failures that a retry can actually fix.
///
/// Only a failed LOAD, or a directory sync that failed after the rename,
/// disables the store for the rest of the daemon's life. An ordinary open,
/// write, fsync or rename failure just returns false -- a full disk that the
/// user then clears, say -- and trying again a few seconds later works. A
/// reconnect covers the permanent case, because only a restarted daemon clears
/// it.
void KSession::_scheduleNoteMigrationRetry()
{
    if (m_pendingMigrationFrom.isEmpty()) return;
    if (m_migrationAttempts >= 2) {
        emit noteMigrationFinished(false);   // keeps pendingNoteMigrationFrom()
        return;
    }
    if (!m_migrationRetryTimer) {
        m_migrationRetryTimer = new QTimer(this);
        m_migrationRetryTimer->setSingleShot(true);
        m_migrationRetryTimer->setInterval(3000);
        connect(m_migrationRetryTimer, &QTimer::timeout, this,
                [this]() { _sendNoteMigration(); });
    }
    m_migrationRetryTimer->start();
}

void KSession::setAttentionFlagged(bool flagged)
{
    if (m_attentionFlagged == flagged)
        return;
    m_attentionFlagged = flagged;
    sendSessionRuntimeState();
}

int KSession::updateSessionMeta(uint32_t windowId, uint16_t tabIndex,
                                 const QString &customTitle,
                                 const QString &customWindowTitle,
                                 const QString &displayTitle,
                                 int fgR, int fgG, int fgB,
                                 int bgR, int bgG, int bgB,
                                 const QString &windowUuid, const QString &windowFounder,
                                 const QVariantMap &pane,
                                 int frameR, int frameG, int frameB)
{
    if (!m_session)
        return 0;

    QString uuid = m_session->daemonSessionId();
    if (uuid.isEmpty())
        return 0;

    auto *dc = Konsole::DaemonClient::instance();
    if (!dc->isConnected())
        return 0;

    const QByteArray block = pane.isEmpty() ? QByteArray()
        : Konsole::DaemonClient::paneBlock(pane.value(QStringLiteral("tabId")).toString(),
                                           pane.value(QStringLiteral("index")).toInt(),
                                           pane.value(QStringLiteral("count")).toInt(),
                                           pane.value(QStringLiteral("place")).toString(),
                                           pane.value(QStringLiteral("name")).toString(),
                                           pane.value(QStringLiteral("autoTitle")).toString(),
                                           pane.value(QStringLiteral("main")).toBool(),
                                           pane.value(QStringLiteral("orchestrator")).toString());
    const auto inByte = [](int v) { return v >= 0 && v <= 255; };
    QByteArray frameRgb;
    if (inByte(frameR) && inByte(frameG) && inByte(frameB)) {
        frameRgb.append(static_cast<char>(frameR));
        frameRgb.append(static_cast<char>(frameG));
        frameRgb.append(static_cast<char>(frameB));
    }
    return dc->sendSessionMeta(uuid.toLatin1(), windowId, tabIndex, customTitle, customWindowTitle, displayTitle,
                                static_cast<uint8_t>(qBound(0, fgR, 255)),
                                static_cast<uint8_t>(qBound(0, fgG, 255)),
                                static_cast<uint8_t>(qBound(0, fgB, 255)),
                                static_cast<uint8_t>(qBound(0, bgR, 255)),
                                static_cast<uint8_t>(qBound(0, bgG, 255)),
                                static_cast<uint8_t>(qBound(0, bgB, 255)),
                                windowUuid.toLatin1(), windowFounder.toLatin1(), block, frameRgb);
}

bool KSession::remoteOwnsSize() const
{
    return m_session ? m_session->remoteOwnsSize() : false;
}

bool KSession::remoteWatching() const
{
    return m_session ? m_session->remoteWatching() : false;
}

QString KSession::remoteControllerName() const
{
    return m_session ? m_session->remoteControllerName() : QString();
}

QVector<Konsole::PromptSource> KSession::promptSources() const
{
    return m_session ? m_session->promptSources() : QVector<Konsole::PromptSource>();
}

void KSession::restoreSessionControl()
{
    if (m_session)
        m_session->restoreSessionControl();
}

void KSession::syncTerminalSize()
{
    if (m_session)
        QMetaObject::invokeMethod(m_session, "updateTerminalSize", Qt::DirectConnection);
}

void KSession::refresh()
{
    if (m_session)
        m_session->refresh();
}

QVariantMap KSession::styledScreen() const
{
    if (!m_session || !m_session->emulation())
        return QVariantMap();
    QStringList lines, styles;
    int cursorRow = -1, cursorIndex = -1;
    m_session->emulation()->styledScreen(lines, styles, cursorRow, cursorIndex);
    return QVariantMap{ { QStringLiteral("lines"), lines },
                        { QStringLiteral("styles"), styles },
                        { QStringLiteral("cursorRow"), cursorRow },
                        { QStringLiteral("cursorIndex"), cursorIndex } };
}

bool KSession::questionOnScreen()
{
    if (!m_session || !m_session->emulation())
        return false;
    QStringList rows;
    int cursorRow = -1;
    aaScreenText(&rows, &cursorRow);
    return questionOnScreenIn(rows, cursorRow);
}

QVariantMap KSession::questionAsked()
{
    if (!m_session || !m_session->emulation())
        return {};
    QStringList rows;
    int cursorRow = -1;
    aaScreenText(&rows, &cursorRow);
    return questionAskedIn(rows, cursorRow);
}

QString KSession::arrowKey(bool up) const
{
    const bool appCursorKeys = m_session && m_session->emulation() && m_session->emulation()->programAppCursorKeys();
    return Konsole::claudeTrustKey(up, appCursorKeys);
}

bool KSession::sendQuestionKeys(const QString &keys)
{
    if (!m_session || keys.isEmpty())
        return false;
    if (m_aaKeyAt.isValid() && m_aaKeyAt.elapsed() < kQuestionKeysHoldMs)
        return false;
    m_questionKeysAt.start();
    if (!m_questionKeysTimer) {
        m_questionKeysTimer = new QTimer(this);
        m_questionKeysTimer->setSingleShot(true);
        // Not coarse: one of 3.1 s was measured firing up to 152 ms early,
        // inside the hold, and that scan, held, would be the last.
        m_questionKeysTimer->setTimerType(Qt::PreciseTimer);
        connect(m_questionKeysTimer, &QTimer::timeout, this, &KSession::runAutoAnswerScan);
    }
    // Past the hold's end, as m_questionKeysAt counts it in whole ms.
    m_questionKeysTimer->start(kQuestionKeysHoldMs + 100);
    m_session->sendText(keys);
    return true;
}

// A row with the side borders of the boxes it is in taken off ("│ │ pwd │ │"
// -> "pwd"), its spaces at both ends too; `boxed` says whether it had any.
static QString questionRowText(const QString &row, bool *boxed = nullptr)
{
    static const QString kSides = QStringLiteral(u"\u2502\u2503");   // │ ┃
    int from = 0, to = row.size();
    bool sides = false;
    for (;;) {
        while (from < to && row.at(from).isSpace())
            ++from;
        while (to > from && row.at(to - 1).isSpace())
            --to;
        if (from < to && kSides.contains(row.at(from))) {
            ++from;
            sides = true;
            if (to > from && kSides.contains(row.at(to - 1)))
                --to;
            continue;
        }
        break;
    }
    if (boxed)
        *boxed = sides;
    return row.mid(from, to - from);
}

// Whether a row is a question's key hints: it names Return, Escape or the
// arrow keys ("↑/↓ to navigate · enter to select · esc to cancel", "enter
// submit   ⌃] skip", "Press enter to confirm or esc to cancel").
static bool questionHintsRow(const QString &row)
{
    static const QRegularExpression kKeys(QStringLiteral(u"\\b(enter|esc)\\b|\u2191/?\u2193"),
                                          QRegularExpression::CaseInsensitiveOption);
    return kKeys.match(row).hasMatch();
}

// Whether a row is a rule across the screen, "────".
static bool questionRuleRow(const QString &row)
{
    const QString text = row.trimmed();
    return text.size() >= 3 && text.count(QChar(0x2500)) == text.size();
}

// Whether the last list in rows [first, end) is a draft in the program's
// input box, a rule right over it and right under it ("❯ 1. Fix the tests"
// typed in Claude Code's, Copilot CLI's or Codex's): a question hides that
// box while it waits, and sets its list apart with a blank row or its key
// hints. Answering such a "question" would send the draft.
static bool questionInInputBox(const QStringList &rows, int first, int end)
{
    PromptBlock block;
    if (!find_prompt(rows.mid(first, end - first).join(QLatin1Char('\n')).toStdString(), block))
        return false;
    const int top = first + int(block.first_line) - 1, bottom = first + int(block.last_line) + 1;
    return top >= 0 && bottom < rows.size() && questionRuleRow(rows.at(top)) && questionRuleRow(rows.at(bottom));
}

// The rows of `rows` a question waiting on the screen is read from, [first,
// end), the cursor on row `cursorRow`; false for none, as
// question_on_screen() reads that part (shared/prompt_block.h).
static bool questionRegion(const QStringList &rows, int cursorRow, int *firstOut, int *endOut)
{
    const auto asks = [&rows](int first, int end) {
        return question_on_screen(rows.mid(first, end - first).join(QLatin1Char('\n')).toStdString())
               && !questionInInputBox(rows, first, end);
    };
    // The question waiting is the one at the cursor: Claude Code parks it on
    // the pointed option while its box waits (as the auto-answer reads it,
    // autoAnswerCursorAtPrompt). A list elsewhere on the screen is the
    // transcript's: a prompt sent earlier shows as "❯ 1. ..." over its reply,
    // the input box and the cursor under them (as "> 1. ..." in
    // Antigravity's). So the cursor's paragraph is read, the cursor on it or
    // under it past blank rows, with the three rows after it, where a list's
    // key hints are. A cursor not known is at none.
    const auto blank = [&rows](int i) { return i >= rows.size() || rows.at(i).trimmed().isEmpty(); };
    if (cursorRow >= 0) {
        int last = qMin(cursorRow, int(rows.size()) - 1);
        while (last >= 0 && blank(last))
            --last;
        if (last >= 0) {
            int first = last;
            while (first > 0 && !blank(first - 1))
                --first;
            while (!blank(last + 1))
                ++last;
            // Antigravity leaves the cursor where its last redraw ended, not
            // on the pointed option: as its list first shows, on its status
            // row, under the key hints set apart from the list by a blank row
            // ("↑/↓ Navigate · enter Select · esc Skip"); and once a write-in
            // is chosen, in the field it opens under the list, "Your
            // answer:" over it (agy 1.6.1). Where the cursor's paragraph
            // starts with hints that name the arrow keys, a list's, or with
            // that field, the paragraph over it is read with it. Not any key
            // hint: the status row starts with "esc to cancel".
            const bool field = rows.at(first).trimmed() == QLatin1String("Your answer:");
            if (field) {
                // Its key hints are under the field, past the rows it keeps
                // for the answer: "enter Submit · esc Back".
                int hints = last + 1;
                while (hints < rows.size() && hints <= last + 6 && blank(hints))
                    ++hints;
                if (hints < rows.size() && questionHintsRow(rows.at(hints)))
                    last = hints;
            }
            if (field || rows.at(first).contains(QStringLiteral(u"\u2191/\u2193"))) {
                int above = first - 1;
                while (above >= 0 && blank(above))
                    --above;
                if (above >= 0) {
                    first = above;
                    while (first > 0 && !blank(first - 1))
                        --first;
                }
            }
            const int end = qMin(int(rows.size()), last + 1 + 3);
            if (asks(first, end)) {
                *firstOut = first;
                *endOut = end;
                return true;
            }
        }
    }
    // Others leave the cursor away from their question: Copilot CLI on a row
    // it redrew last over it ("○ Asking user ...", "! ... awaiting
    // approval"), Codex on its "Working" row over the list of its
    // request_user_input (all measured: Copilot CLI 1.0.129, Codex 0.179).
    // There the question is the screen's last list (find_prompt's), its key
    // hints right under it and after them nothing but two rows at most to the
    // screen's end: a rule, a status row, a box's edge. A list in a prompt
    // sent earlier or in an answer has no key hints under it, or the input
    // box and its status rows after them -- as Codex's welcome list does
    // ("Your 2026 Codex Recap"), which takes a prompt while it shows.
    PromptBlock block;
    if (!find_prompt(rows.join(QLatin1Char('\n')).toStdString(), block))
        return false;
    const int listEnd = int(block.last_line);
    int hints = -1;
    for (int i = listEnd + 1; i < rows.size() && i <= listEnd + 3 && hints < 0; ++i)
        if (questionHintsRow(rows.at(i)))
            hints = i;
    if (hints < 0)
        return false;
    int after = 0;
    for (int i = hints + 1; i < rows.size(); ++i)
        after += !blank(i);
    const int first = int(block.first_line), end = hints + 1;
    if (after > 2 || !asks(first, end))
        return false;
    *firstOut = first;
    *endOut = end;
    return true;
}

// Whether a menu of the program's holds the keyboard where no question is
// read (questionRegion): one with no numbers, which find_prompt() reads none
// of -- Copilot CLI's /model ("❯ Copilot Fusion ✓" over its search box, "↑/↓
// to navigate · … · enter to select · esc to cancel" the screen's last row),
// Antigravity's ("> Gemini Helium (current)", "Keyboard: ↑/↓ Navigate …
// enter Select  esc Go Back", its status row under it) (Copilot CLI 1.0.129,
// agy 1.6.1). Text sent there would go into its search box, and Return pick
// what it points at. Read at the screen's end as a question's list is when
// the cursor is away from it: key hints naming the arrow keys, Return and
// Escape among its last three rows, a row pointed at over them. Codex's recap
// list ("↑↓ choose · enter select · esc dismiss") has its input box and
// status rows under it and takes a prompt.
static bool menuOnScreen(const QStringList &rows)
{
    static const QRegularExpression kArrows(QStringLiteral(u"\u2191/?\u2193"));
    static const QRegularExpression kEnter(QStringLiteral("\\benter\\b"), QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression kEscape(QStringLiteral("\\besc\\b"), QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression kPointed(QStringLiteral(u"^[\u276f>\u203a\u25b8]\\s+\\S"));
    int hints = -1;
    for (int i = rows.size() - 1, seen = 0; i >= 0 && seen < 3 && hints < 0; --i) {
        const QString &row = rows.at(i);
        if (row.trimmed().isEmpty())
            continue;
        ++seen;
        if (kArrows.match(row).hasMatch() && kEnter.match(row).hasMatch() && kEscape.match(row).hasMatch())
            hints = i;
    }
    for (int i = hints - 1; i >= 0; --i)
        if (kPointed.match(questionRowText(rows.at(i))).hasMatch())
            return true;
    return false;
}

bool KSession::questionOnScreenIn(const QStringList &rows, int cursorRow)
{
    int first = 0, end = 0;
    return questionRegion(rows, cursorRow, &first, &end) || menuOnScreen(rows);
}

QVariantMap KSession::questionAskedIn(const QStringList &rows, int cursorRow)
{
    int first = 0, end = 0;
    if (!questionRegion(rows, cursorRow, &first, &end)) {
        // Codex keeps a question of its request_user_input closed under its
        // queued inputs ("? 1 question" / "⇧← to answer") while it works on,
        // and takes prompts meanwhile: no question waiting, one to open.
        static const QRegularExpression kClosed(QStringLiteral(u"^\\?\\s+(\\d+)\\s+questions?$"));
        for (int i = rows.size() - 2; i >= 0; --i) {
            const QRegularExpressionMatch m = kClosed.match(rows.at(i).trimmed());
            if (m.hasMatch() && rows.at(i + 1).trimmed() == QStringLiteral(u"\u21e7\u2190 to answer"))
                return {{QStringLiteral("closed"), m.captured(1).toInt()}};
        }
        if (menuOnScreen(rows))
            return {{QStringLiteral("asked"), true}, {QStringLiteral("menu"), true}};
        return {};
    }
    // Read where questionOnScreen() reads it, so that what is shown is what
    // keeps a prompt out of it; and its list as find_prompt() reads one, as
    // every answerer of a question does.
    QVariantMap out{{QStringLiteral("asked"), true}};
    PromptBlock block;
    if (!find_prompt(rows.mid(first, end - first).join(QLatin1Char('\n')).toStdString(), block))
        return out;

    // Each option as the card shows it: `label`, find_prompt's, by which an
    // option is told apart; `title`, its first row's words, a box ticked or
    // not ("[ ] Ham", "[✔] Ham") taken off into `checked`; and `note`, a
    // second column on that row (Codex: "Allow   Run the tool and continue")
    // and the rows its label goes on over: a description (Claude Code's,
    // Codex's) or a long label wrapped (Copilot CLI's). Not a row set left of
    // its words: under a box to tick, Claude Code's "Next" under the last,
    // passed over; else what comes after the list, which ends the option
    // (Claude Code's "▸ More models" under /model's, Codex's "↓" and key
    // hints). An option's first row is the one its label starts with.
    static const QRegularExpression kLead(QStringLiteral(u"^(?:[\u203a\u276f\u25cf\u25b6\u25c9>](?:[ \u00a0]|(?=\\d)))?\\s*(?:\\d+\\.\\s+)?"));
    static const QRegularExpression kBox(QStringLiteral(u"^\\[( |\u2714|\u2713|x|X)\\]\\s+"));
    static const QRegularExpression kColumn(QStringLiteral("\\s{3,}"));
    const int listFirst = first + int(block.first_line), listLast = first + int(block.last_line);
    QVariantList options;
    int row = listFirst;
    for (size_t k = 0; k < block.options.size(); ++k) {
        const QString label = QString::fromStdString(block.options[k].label);
        const QString next = k + 1 < block.options.size() ? QString::fromStdString(block.options[k + 1].label) : QString();
        const auto words = [&](int i) { return questionRowText(rows.at(i)).remove(kLead); };
        while (row < listLast && !label.startsWith(words(row)))
            ++row;
        QString title = words(row), note;
        QVariantMap option{{QStringLiteral("label"), label}, {QStringLiteral("number"), int(block.options[k].number)}};
        const QRegularExpressionMatch box = kBox.match(title);
        if (box.hasMatch()) {
            option.insert(QStringLiteral("checked"), box.captured(1) != QLatin1String(" "));
            title.remove(0, box.capturedLength());
        }
        const QRegularExpressionMatch column = kColumn.match(title);
        if (column.hasMatch()) {
            note = title.mid(column.capturedEnd());
            title.truncate(column.capturedStart());
        }
        const int titleAt = rows.at(row).indexOf(title);
        for (++row; row <= listLast; ++row) {
            const QString more = questionRowText(rows.at(row));
            if (more.isEmpty() || (!next.isEmpty() && next.startsWith(words(row)) && !words(row).isEmpty()))
                break;
            if (rows.at(row).indexOf(more) < titleAt) {
                if (box.hasMatch())
                    continue;
                break;
            }
            note += (note.isEmpty() ? QString() : QStringLiteral(" ")) + more;
        }
        option.insert(QStringLiteral("title"), title);
        option.insert(QStringLiteral("note"), note);
        options << option;
    }
    out.insert(QStringLiteral("options"), options);
    out.insert(QStringLiteral("pointed"), int(block.pointed));
    out.insert(QStringLiteral("numbered"), block.numbered);

    // What is shown over the list, up to where the program set it apart from
    // what came before: a rule or a box's edge outside any box (Claude Code's
    // and Antigravity's rule over the question, Copilot's box top), two blank
    // rows once something has been read (Codex's and Antigravity's
    // questions, with no rule over them; Codex sets its leave to run a
    // command two blank rows over its list), or a screenful's worth. One
    // inside the question's box -- Copilot's rule under its title, the box
    // around the command it asks about -- is passed over.
    constexpr int kMostRows = 12;
    const auto drawnOnly = [](const QString &s) {
        for (const QChar c : s)
            if (!c.isSpace() && (c.unicode() < 0x2500 || c.unicode() > 0x257F))
                return false;
        return true;
    };
    QStringList over;
    int blanks = 0, texts = 0;
    for (int i = listFirst - 1; i >= 0 && texts < kMostRows; --i) {
        const QString &raw = rows.at(i);
        bool boxed = false;
        const QString text = questionRowText(raw, &boxed);
        if (text.isEmpty()) {
            if (texts > 0 && ++blanks >= 2)
                break;
            over.prepend(QString());
            continue;
        }
        if (drawnOnly(text)) {
            if (boxed)
                continue;
            break;
        }
        blanks = 0;
        ++texts;
        // Its indent kept (a command's, under the words that name it),
        // counted from the row least indented, its side borders gone.
        over.prepend(QString(qMax(0, int(raw.indexOf(text))), QLatin1Char(' ')) + text);
    }
    while (!over.isEmpty() && over.first().isEmpty())
        over.removeFirst();
    while (!over.isEmpty() && over.last().isEmpty())
        over.removeLast();
    int indent = INT_MAX;
    for (const QString &row : std::as_const(over))
        if (!row.isEmpty())
            indent = qMin(indent, int(row.size() - row.trimmed().size()));
    for (QString &row : over)
        row = row.mid(qMin(indent, int(row.size())));
    out.insert(QStringLiteral("text"), over.join(QLatin1Char('\n')));

    QStringList hints;
    for (int i = listLast + 1; i < end; ++i) {
        const QString hint = questionRowText(rows.at(i));
        if (!hint.isEmpty() && !drawnOnly(hint))
            hints << hint;
    }
    out.insert(QStringLiteral("hints"), hints.join(QLatin1Char('\n')));
    return out;
}

QString KSession::getRecentPlainText(int maxLines) const
{
    if (!m_session)
        return QString();
    return m_session->getRecentPlainText(maxLines);
}

void KSession::sendTranscriptFingerprint()
{
    if (!m_session)
        return;
    const QString sid = m_session->daemonSessionId();
    if (sid.isEmpty())
        return;   // not a persistent (daemon) session — nothing to fingerprint

    // Build the fingerprint from the rendered conversation: several DISTINCTIVE
    // lines (each >= 40 chars) drawn from the conversation BODY (TUI chrome and
    // the input box are filtered out by buildTranscriptFingerprint). The daemon
    // matches these against the candidate Claude .jsonl transcripts.
    //
    // SAMPLE SIZE 200 lines. getRecentPlainText() runs synchronously on the GUI
    // thread (writeToStream -> PlainTextDecoder over the grid), so its cost is paid
    // ON the render thread and directly competes with fullscreen-scroll painting.
    // 200 lines comfortably covers the visible claude TUI screen (plus a little
    // scrollback above the input/status chrome at the bottom): the chrome-stripped
    // selector still finds enough real prose lines to clear the daemon's >=2
    // distinct-line bind floor against its 1 MB transcript tail, so bind-on-connect
    // is unaffected — while halving the per-request work vs the former 400, which was
    // re-run back-to-back for multiple unbindable sessions during a scroll and lagged
    // it. The daemon now also stops re-requesting a static, stuck-below-floor screen
    // (changed-screen gate + backoff), so this heavier-than-needed wide sample is no
    // longer repeated on an unchanging screen.
    const QString text = m_session->getRecentPlainText(/*maxLines=*/200);
    const QByteArray fp = Konsole::DaemonClient::buildTranscriptFingerprint(text);

    if (fp.isEmpty())
        return;   // not enough distinctive text yet (e.g. blank/boot screen)

    Konsole::DaemonClient::instance()->sendTranscriptFingerprint(
        sid.toUtf8(), fp);
}

QByteArray KSession::captureScrollback() const
{
    if (!m_session)
        return QByteArray();
    return m_session->captureScrollback();
}

QByteArray KSession::captureRenderedScrollbackForPersist() const
{
    if (!m_session)
        return QByteArray();
    // Lines held back while a repaint is decided are saved with the rest.
    if (Konsole::Emulation *emulation = m_session->emulation())
        emulation->flushHeldHistory();
    return m_session->captureRenderedScrollbackForPersist();
}

void KSession::setSkipRepaintedHistory(bool on)
{
    if (m_session && m_session->emulation())
        m_session->emulation()->setSkipRepaintedHistory(on);
}

void KSession::feedScrollback(const QByteArray &data, int rows, int cols)
{
    if (m_session)
        m_session->feedScrollback(data, rows, cols);
}

void KSession::keepOlderScrollback(const QByteArray &data)
{
    if (m_session)
        m_session->keepOlderScrollback(data);
}

bool KSession::canClearHistory() const
{
    return m_session && m_session->canClearHistory();
}

bool KSession::clearHistoryKeepingScreen()
{
    return m_session && m_session->clearHistoryKeepingScreen();
}

int KSession::screenLines() const
{
    return (m_session && m_session->emulation())
        ? m_session->emulation()->imageSize().height() : 0;
}

int KSession::screenColumns() const
{
    return (m_session && m_session->emulation())
        ? m_session->emulation()->imageSize().width() : 0;
}

qint64 KSession::daemonCreatedAt() const
{
    return m_session ? m_session->daemonCreatedAt() : 0;
}

void KSession::setRestoreCreatedAt(qint64 createdAt)
{
    if (m_session)
        m_session->setRestoreCreatedAt(createdAt);
}

bool KSession::scrollbackDirty() const
{
    if (!m_session)
        return false;
    return m_session->scrollbackDirty();
}

void KSession::clearScrollbackDirty()
{
    if (m_session)
        m_session->clearScrollbackDirty();
}

void KSession::sendProfileIndex(int index)
{
    if (!m_session)
        return;

    QString uuid = m_session->daemonSessionId();
    if (uuid.isEmpty())
        return;

    auto *dc = Konsole::DaemonClient::instance();
    if (!dc->isConnected())
        return;

    dc->sendProfileIndex(uuid.toLatin1(), static_cast<uint16_t>(index));
}

void KSession::sendAutoAnswerSessionPhrases(int listVersion)
{
    if (!m_session) return;
    QString uuid = m_session->daemonSessionId();
    if (uuid.isEmpty()) return;
    auto *dc = Konsole::DaemonClient::instance();
    if (!dc->isConnected()) return;
    dc->sendAutoAnswerSessionPhrases(uuid.toLatin1(),
                                     static_cast<quint32>(listVersion),
                                     autoAnswerEnabledPhrases());
}

void KSession::sendAutoAnswerPolicy(bool enabled)
{
    if (!m_session)
        return;

    QString uuid = m_session->daemonSessionId();
    if (uuid.isEmpty())
        return;

    auto *dc = Konsole::DaemonClient::instance();
    if (!dc->isConnected())
        return;

    dc->sendAutoAnswerPolicy(uuid.toLatin1(), enabled);
}

// ---------------------------------------------------------------------------
// App-side auto-answer permission-prompt DETECTION + INJECTION (Phase 2).
//
// We scan the EMULATOR's already-rendered visible grid (not the raw daemon byte
// stream) because the emulator has already resolved Claude's absolute-cursor /
// CHA-column dialect into a clean grid — making detection immune to the byte
// recognizer's dialect fragility. On a confirmed box, option 1 its once-only yes,
// for an enabled session, runAutoAnswerScan() injects the answer, Enter, once, and
// again on each recheck (aaRecheckSoon) that finds the box still waiting.
// ---------------------------------------------------------------------------

static os_log_t aaLog()
{
    static os_log_t log = os_log_create("jp.bitsbytes.crt-plus", "autoanswer");
    return log;
}

// Blank-row test for a remote login's auto-answer misfire guard: a row is blank when every
// cell is NUL or space. Used to find the last INKED row, which is the true
// content bottom the guard anchors on (the grid height overstates it — a
// Windows/ConPTY shell leaves ~20 trailing blank rows below the live prompt).
static bool aaRowIsBlank(const QString &r)
{
    for (int x = 0; x < r.size(); ++x) {
        const char16_t u = r.at(x).unicode();
        if (u != 0 && u != 0x20) return false;
    }
    return true;
}


// ===========================================================================
// Auto-answer AUDIT sink (PERMANENT). Every auto-approval appends one durable line here: the
// accountability record of what auto-answer accepted on the user's behalf.
// Preferred location ~/Library/Application Support/CRT Plus/auto-answer-audit.log
// (dir created on demand), next to the rest of CRT Plus's data; falls back to
// the private per-user socket directory if that is unwritable. A log an earlier
// build left in the old crt-plus folder is moved there first, and that folder removed once it is empty. If the
// move fails, the old log stays in use, so the history stays in one file and a
// later launch retries.
// ===========================================================================
static QString aaAuditPath()
{
    static QString cached = []() -> QString {
        const QString support = QDir::homePath() +
            QStringLiteral("/Library/Application Support");
        const QString dir = support + QStringLiteral("/CRT Plus");
        if (QDir().mkpath(dir)) {
            const QString oldDir = support + QStringLiteral("/crt-plus");
            const QString oldLog = oldDir + QStringLiteral("/auto-answer-audit.log");
            QString path = dir + QStringLiteral("/auto-answer-audit.log");
            if (!QFile::exists(path) && QFile::exists(oldLog)) {
                if (QFile::rename(oldLog, path))
                    QDir().rmdir(oldDir);   // refused while anything else is left in it
                else
                    path = oldLog;
            }
            const int fd = diagnostic::open_file(path.toStdString());
            if (fd >= 0) {
                close(fd);
                return path;
            }
        }
        return QString::fromStdString(diagnostic::path("crt-plus-auto-answer-audit.log"));
    }();
    return cached;
}

static bool aaOpenAudit(QFile &file)
{
    const int fd = diagnostic::open_file(aaAuditPath().toStdString());
    if (fd < 0) return false;
    if (file.open(fd, QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text,
                  QFileDevice::AutoCloseHandle)) return true;
    close(fd);
    return false;
}

// One line of the audit log: "<iso-time> session=<8|none|all> <what>". Every
// record below is written by it.
static void aaAuditWrite(const QString &sess, const QString &what)
{
    QFile f;
    if (!aaOpenAudit(f))
        return;
    QString rec = QDateTime::currentDateTime().toString(Qt::ISODateWithMs);
    rec += QStringLiteral(" session=") + (sess.isEmpty() ? QStringLiteral("none") : sess);
    rec += QLatin1Char(' ') + what;
    f.write(rec.toUtf8());
    f.write("\n");
    f.close();
}

// Auto-answer DECLINE records, written to the same file as the answers.
//
// Without them a box that is declined leaves no trace, and why it was not
// answered cannot be told. Kept small enough to stay in permanently:
//
//   * numbers and identifiers ONLY, never screen text, which is the person's
//     terminal content. `prefix` is the phrase from OUR OWN configured list,
//     not something scraped off the screen.
//   * deduped on a caller-supplied key: the key last declined, declined again
//     within AA_DECLINE_MIN_GAP_MS, writes nothing, however long that goes on.
//     So a box that sits declined under a spinner writes ONE line rather than
//     one per screen update, and the next box, for the same reason, its own.
//     Another key is written at once: its box may wait on a quiet screen, with
//     no later scan to write it.
static constexpr qint64 AA_DECLINE_MIN_GAP_MS = 2000;

void KSession::aaDeclineLog(const QString &key, const QString &line)
{
    // A recheck after an answer (aaRecheckSoon) looks again at a screen the
    // scan its output started has seen and logged; while a prompt waits its
    // declines would add a line every kAutoAnswerRecheckMs, longer than the gap.
    if (m_aaRecheckDue)
        return;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const bool again = key == m_aaLastDeclineKey && now - m_aaLastDeclineMs < AA_DECLINE_MIN_GAP_MS;
    m_aaLastDeclineKey = key;
    m_aaLastDeclineMs = now;    // of this decline, written or not
    if (again)
        return;

    aaAuditWrite(m_session ? m_session->daemonSessionId().left(8) : QString(), line);
}

// A switch's change: "<iso-time> session=<8|all> STATE <name>=<0|1>".
static void aaAuditState(const QString &sess, const char *name, bool on)
{
    aaAuditWrite(sess, QStringLiteral("STATE ") + QLatin1String(name) + QLatin1Char('=')
                           + (on ? QLatin1Char('1') : QLatin1Char('0')));
}

// An answer sent again (on a recheck, kAutoAnswerRecheckFirstMs) is the same
// record after "RESEND n=<tries> ", n counting the answers sent for that
// prompt, the first one included.
static QString aaResendPrefix(int tries)
{
    return tries > 1 ? QStringLiteral("RESEND n=") + QString::number(tries) + QLatin1Char(' ')
                     : QString();
}

// An answer to one of Claude Code's boxes:
//   "<iso-time> session=<8> [ai=remote] variant=<id> opt1=\"<label>\" sent=\"Enter\""
static void aaAuditLog(const QString &sess, const QString &variantId,
                       const QString &opt1Label, bool remote, int tries = 1)
{
    QString what = aaResendPrefix(tries);
    if (remote)
        what += QStringLiteral("ai=remote ");
    what += QStringLiteral("variant=")  + variantId;
    what += QStringLiteral(" opt1=\"")  + opt1Label + QLatin1Char('"');
    what += QStringLiteral(" sent=\"Enter\"");
    aaAuditWrite(sess, what);
}

// The same record for the prompt path (the AI programs other than Claude Code):
//   "<iso-time> session=<8> ai=<name> phrase=<id> opt1=\"<label>\" sent=\"Enter\""
// The label is option 1's as read off the screen, the one Enter took.
static void aaAuditPromptLog(const QString &sess, const QString &aiName,
                             const QString &phraseId, const QString &opt1Label, int tries = 1)
{
    QString what = aaResendPrefix(tries) + QStringLiteral("ai=") + aiName;
    what += QStringLiteral(" phrase=")  + phraseId;
    what += QStringLiteral(" opt1=\"")  + opt1Label + QLatin1Char('"');
    what += QStringLiteral(" sent=\"Enter\"");
    aaAuditWrite(sess, what);
}

// The record for Claude Code's folder-trust question (runClaudeTrustScan),
// written once Return has gone:
//   "<iso-time> session=<8> variant=claude.trust answer=\"Yes, I trust this folder\" sent=\"Down,Enter\""
static void aaAuditTrustLog(const QString &sess)
{
    aaAuditWrite(sess, QStringLiteral("variant=claude.trust answer=\"Yes, I trust this folder\" sent=\"Down,Enter\""));
}

void KSession::setAutoAnswerEnabled(bool enabled)
{
    // Record every transition. When auto-answer is OFF the scan is never even
    // scheduled, so NO decline can be written and the log is silent in a way that
    // looks identical to "no prompts appeared" -- which is precisely how an
    // un-armed tab went undiagnosed. One line per toggle costs nothing and makes
    // "was this session ever armed?" answerable from the same file.
    if (m_autoAnswerEnabled != enabled)
        aaAuditState(m_session ? m_session->daemonSessionId().left(8) : QString(), "enabled", enabled);
    if (m_autoAnswerEnabled == enabled) {
        return;
    }
    m_autoAnswerEnabled = enabled;

    if (enabled) {
        if (!m_autoAnswerDebounce) {
            m_autoAnswerDebounce = new QTimer(this);
            m_autoAnswerDebounce->setSingleShot(true);
            // No wait for the output to settle: a prompt is seen as soon as it
            // is on screen. The zero-length timer only gathers the screen
            // updates of one pass of the event loop into one scan.
            m_autoAnswerDebounce->setInterval(0);
            connect(m_autoAnswerDebounce, &QTimer::timeout,
                    this, &KSession::runAutoAnswerScan);
        }
        // Scan on every emulator screen update. Emulation processes PTY bytes
        // and emits outputChanged() for ALL sessions regardless of tab
        // visibility or paint (Session::onReceiveBlock -> _emulation->receiveData
        // -> showBulk, 10 to 40 ms after the data), so background tabs are
        // covered too.
        if (m_session && m_session->emulation() && !m_autoAnswerConn) {
            m_autoAnswerConn = connect(m_session->emulation(),
                                       &Konsole::Emulation::outputChanged,
                                       this, [this]() {
                if (m_autoAnswerEnabled && m_autoAnswerDebounce) {
                    m_aaFgRetries = 0;
                    m_autoAnswerDebounce->start();
                }
            });
        }
        // Claude Code can show two boxes in a row whose rows are the same cell
        // for cell -- one MCP tool asked for twice, by two background agents or
        // by two parallel calls -- and the screen between them can last 15 ms,
        // within one of the emulator's screen updates, so no scan may see it
        // and the second box would read as the one already answered.
        // While an answer to Claude Code in this tab holds the latch, every block
        // of output is looked at as it reaches the screen (receivedData follows
        // the block into the emulator), and the latch goes once no known
        // question is left on screen. Nothing is answered here: the next scan
        // decides as always.
        if (m_session && !m_autoAnswerBlockConn) {
            m_autoAnswerBlockConn = connect(m_session, &Konsole::Session::receivedData,
                                            this, [this]() {
                if (!m_aaLatchActive || !m_aaLatchLocal || !m_session->emulation())
                    return;
                QVector<QString> rows;
                int curRow = -1, curCol = -1;
                m_session->emulation()->currentScreenSnapshot(rows, curRow, curCol);
                if (Konsole::autoAnswerQuestionGone(rows)) {
                    m_aaLatchActive = false;
                    m_aaLatchHash = 0;
                }
            });
        }
        // A prompt already waiting on a quiet screen gets no output to start a
        // scan, so look once now.
        m_aaFgRetries = 0;
        m_autoAnswerDebounce->start();
    } else {
        if (m_autoAnswerConn) {
            disconnect(m_autoAnswerConn);
            m_autoAnswerConn = QMetaObject::Connection();
        }
        if (m_autoAnswerBlockConn) {
            disconnect(m_autoAnswerBlockConn);
            m_autoAnswerBlockConn = QMetaObject::Connection();
        }
        if (m_autoAnswerDebounce)
            m_autoAnswerDebounce->stop();
        if (m_aaRecheckTimer)
            m_aaRecheckTimer->stop();
        if (m_aaFirstTimer)
            m_aaFirstTimer->stop();
        m_aaBoxSeen.invalidate();
        m_aaLatchActive = false;
        m_aaLatchHash = 0;
        m_aaLatchSignature.clear();
    }
}

QStringList KSession::autoAnswerEnabledPhrases() const
{
    QStringList out(m_autoAnswerEnabledPhrases.begin(), m_autoAnswerEnabledPhrases.end());
    out.sort();
    return out;
}

void KSession::setAutoAnswerEnabledPhrases(const QStringList &phraseIds)
{
    // Unchanged-value early return, matching setAutoAnswerEnabled. Harmless
    // today (no timer re-arm, no latch reset) but it keeps the call
    // self-limiting if side effects are ever added.
    // An id with no AI prefix is one saved before the prefixes existed -- by
    // this app, or by the daemon for a session it kept -- and every phrase of
    // that time was Claude Code's: it names the same phrase as "claude.<id>".
    QSet<QString> next;
    for (const QString &id : phraseIds) {
        if (id.isEmpty()) continue;
        next.insert(Konsole::autoAnswerAiOfId(id) ? id : QStringLiteral("claude.") + id);
    }
    if (m_autoAnswerPhrasesSeeded && next == m_autoAnswerEnabledPhrases)
        return;

    m_autoAnswerEnabledPhrases = next;
    // Seeded even for an empty list: "the user switched everything off" must not
    // be mistaken for "not configured yet" and re-seeded from the built-ins.
    m_autoAnswerPhrasesSeeded = true;
}

void KSession::runAutoAnswerScan()
{
    if (!m_autoAnswerEnabled || !m_session || !m_session->emulation())
        return;
    // Held by keys answering a question from elsewhere (sendQuestionKeys);
    // m_questionKeysTimer scans again once that is over.
    if (m_questionKeysAt.isValid() && m_questionKeysAt.elapsed() < kQuestionKeysHoldMs)
        return;

    // The program in the tab's foreground decides the path: Claude Code's boxes
    // are matched row by row below, the other AI programs' prompts by
    // runAutoAnswerPromptScan. In a remote login (ssh) the AI on the far end is
    // not known: a Claude Code box is looked for first, and when none matched,
    // the prompts of every other AI. Any other program -- a shell, an editor --
    // gets no answer, and neither does a box still on screen after its program left.
    // Each path's one-shot latch is left alone here; the path releases it when
    // its prompt has gone from the screen.
    //
    // For a session the daemon keeps, the foreground is what the daemon last
    // relayed, up to two seconds behind, so a prompt shown as soon as its
    // program starts can be scanned before the program's name has arrived.
    // Such a scan looks again a few times, a second apart, unless new output
    // starts a fresh scan first.
    const QString program = m_session->foregroundProgram();
    const Konsole::AutoAnswerAi *ai = Konsole::autoAnswerAiOfProgram(program);
    const bool remote = !ai && Konsole::autoAnswerRemoteLogin(program);
    if (!ai && !remote) {
        // An answered prompt stays latched until a scan sees the screen without
        // it, and that scan can come when no AI program is in the foreground any
        // more: the program ended right after the answer. The screen is looked
        // at here for that alone; nothing is answered.
        if ((m_aaLatchActive || !m_aaLatchSignature.isEmpty())
                && !Konsole::autoAnswerPromptOnScreen(aaScreenText())) {
            m_aaLatchActive = false;
            m_aaLatchHash = 0;
            m_aaLatchSignature.clear();
        }
        if (m_aaFgRetries < Konsole::kAutoAnswerFgRetries) {
            ++m_aaFgRetries;
            QTimer::singleShot(Konsole::kAutoAnswerFgRetryMs, this, [this]() {
                if (m_autoAnswerEnabled && m_autoAnswerDebounce)
                    m_autoAnswerDebounce->start();
            });
        }
        return;
    }
    m_aaFgRetries = 0;

    // Per-session phrase set, seeded from the built-ins the first time a scan
    // needs it and never again (setAutoAnswerEnabledPhrases marks a deliberate
    // empty set as seeded too). Both paths read it.
    if (!m_autoAnswerPhrasesSeeded) {
        for (const Konsole::AutoAnswerPhrase &p : Konsole::autoAnswerDefaultPhrases())
            if (p.defaultEnabled)
                m_autoAnswerEnabledPhrases.insert(p.id);
        m_autoAnswerPhrasesSeeded = true;
    }

    if (ai && !ai->claude) {
        runAutoAnswerPromptScan(Konsole::autoAnswerPhrasesOf(*ai), QString::fromLatin1(ai->name), false);
        return;
    }

    // In a remote login the decline lines below say so, as the prompt path's
    // lines name the AI.
    const auto decline = [this, remote](const QString &key, const QString &line) {
        aaDeclineLog(key, remote ? line + QStringLiteral(" ai=remote") : line);
    };

    QVector<QString> rows;
    int curRow = -1, curCol = -1;
    m_session->emulation()->currentScreenSnapshot(rows, curRow, curCol);
    if (rows.isEmpty())
        return;

    // In a tab running Claude Code a known question with the pointer on its
    // once-only "Yes" and the cursor at it is answered, and nothing else is
    // checked: the box goes once answered, and the latch below answers it once.
    // In a remote login no AI is known to run in the tab, so the screen has to
    // show the whole box, its key hints included, at the bottom of the output.
    Konsole::AutoAnswerDiag diag;
    const Konsole::AutoAnswerMatch m = Konsole::detectAutoAnswerPrompt(rows, &diag, remote);

    if (!m.matched) {
        // Only interesting when SOMETHING box-like was on screen: a known question
        // prefix that failed a predicate, or an unrecognised candidate the detector
        // captured. A genuinely empty screen has neither and must not be logged.
        if (!diag.attempts.isEmpty() || diag.candidateRow >= 0) {
            decline(QStringLiteral("nomatch|") + diag.questionPrefix
                        + QLatin1Char('|') + diag.failReason,
                    QStringLiteral("DECLINE reason=no_variant_matched prefix=\"")
                        + diag.questionPrefix + QStringLiteral("\" failed=")
                        + (diag.failReason.isEmpty() ? QStringLiteral("(none)") : diag.failReason)
                        + QStringLiteral(" attempts=") + QString::number(diag.attempts.size()));
        }
        // Box gone from the visible grid -> re-arm so the next genuine box logs.
        // In a remote login an answered box whose prompt is still on screen has
        // only lost part of itself to a redraw (its footer, say), and stays
        // latched until that prompt is gone or replaced.
        const bool boxStillShown = remote && m_aaLatchSignatureFromBox && !m_aaLatchSignature.isEmpty()
            && Konsole::matchAutoAnswerPrompt(aaScreenText(), Konsole::autoAnswerRemotePhrases(),
                                              m_autoAnswerEnabledPhrases).signature
                   == m_aaLatchSignature;
        if (!boxStillShown) {
            m_aaLatchActive = false;
            m_aaLatchHash = 0;
        }
        m_aaBoxSeen.invalidate();
        if (remote)
            runAutoAnswerPromptScan(Konsole::autoAnswerRemotePhrases(), QStringLiteral("remote"), true);
        return;
    }

    // In a remote login both paths answer one prompt once: the box as the
    // prompt path reads it keys the prompt path's latch too. That path is not
    // run while a box matches, so it cannot see the prompt it answered last
    // leave the screen; its latch is let go here when that prompt is no longer
    // the one on screen. No answer is sent here.
    const QString promptSignature = remote
        ? Konsole::matchAutoAnswerPrompt(aaScreenText(), Konsole::autoAnswerRemotePhrases(),
                                         m_autoAnswerEnabledPhrases).signature
        : QString();
    if (remote && promptSignature != m_aaLatchSignature)
        m_aaLatchSignature.clear();

    // A remote login's misfire guard: the matched box must be anchored near the
    // CONTENT bottom (the live interactive prompt), not stale text higher up.
    // The tolerance (bottomMargin, min 12 rows) covers the input composer /
    // transient task list Claude renders just below the box — observed up to 8
    // rows below the box footer in the field log, well inside the margin. (We
    // snapshot only the visible screen, never scrollback history.)
    if (remote) {
        const int nrows = rows.size();
        const int bottomMargin = qMax(12, nrows / 3);
        // The last NON-BLANK row, NOT the grid height. Windows/ConPTY shells
        // leave ~20 trailing blank rows below the live prompt (54-row grid,
        // content only to row ~33), so `nrows` overstates where "the bottom" is
        // and wrongly suppressed genuine bottom-anchored boxes (2370 in the
        // field log, EVERY one with lastRow == lastNonBlank).
        int lastNonBlank = nrows - 1;
        while (lastNonBlank >= 0 && aaRowIsBlank(rows.at(lastNonBlank)))
            --lastNonBlank;
        if (m.lastRow < lastNonBlank - bottomMargin) {
            decline(QStringLiteral("guard|") + QString::number(m.regionHash),
                    QStringLiteral("DECLINE reason=below_guard_floor variant=") + m.variantId
                        + QStringLiteral(" boxFooterRow=") + QString::number(m.lastRow)
                        + QStringLiteral(" lastNonBlank=") + QString::number(lastNonBlank)
                        + QStringLiteral(" rowsBelowBox=") + QString::number(lastNonBlank - m.lastRow)
                        + QStringLiteral(" bottomMargin=") + QString::number(bottomMargin)
                        + QStringLiteral(" gridRows=") + QString::number(nrows));
            return;
        }
    }

    // In a remote login a shell line can hold a footer's words (echo 'Esc to
    // cancel'); the footer has to start with a key, as key hints do.
    if (remote && m.footerRow >= 0 && !Konsole::autoAnswerKeyHintRow(rows.at(m.footerRow))) {
        decline(QStringLiteral("footer|") + QString::number(m.regionHash),
                QStringLiteral("DECLINE reason=footer_not_key_hints variant=") + m.variantId
                    + QStringLiteral(" footerRow=") + QString::number(m.footerRow));
        return;
    }

    // The box has to be the one waiting for input, not one quoted in a reply
    // with the input box under it, nor, in a remote login, old output with the
    // far end's shell line under it: Enter there would send what the person has
    // written. While its box waits, Claude Code parks the cursor on the pointed
    // option's row (read on every scan of 2.1.326's Bash, MCP, edit and create
    // boxes). So the cursor has to be on the box, below it past blank rows only,
    // or, in a remote login, anywhere above it, where a Windows host's ConPTY
    // may park it. A cursor not known is not at the box.
    if (!Konsole::autoAnswerCursorAtPrompt(rows, m.questionRow, m.lastRow, curRow, remote)) {
        m_aaBoxSeen.invalidate();
        decline(QStringLiteral("cursor|") + QString::number(m.regionHash),
                QStringLiteral("DECLINE reason=cursor_not_at_prompt variant=") + m.variantId
                    + QStringLiteral(" boxRows=") + QString::number(m.questionRow) + QLatin1Char('-')
                    + QString::number(m.lastRow) + QStringLiteral(" cursorRow=") + QString::number(curRow));
        return;
    }

    // Per-session phrase gate. The detector matches every phrase it knows; this
    // session answers only the ones switched on for it. Checked BEFORE the
    // one-shot latch, so a phrase enabled while its box is still on screen can
    // still fire rather than being latched out.
    if (!m.phraseId.isEmpty() && !m_autoAnswerEnabledPhrases.contains(m.phraseId)) {
        QStringList armed(m_autoAnswerEnabledPhrases.begin(), m_autoAnswerEnabledPhrases.end());
        armed.sort();
        decline(QStringLiteral("gate|") + m.phraseId,
                QStringLiteral("DECLINE reason=phrase_not_armed variant=") + m.variantId
                    + QStringLiteral(" phraseId=") + m.phraseId
                    + QStringLiteral(" armed=[") + armed.join(QLatin1Char(',')) + QStringLiteral("]"));
        return;
    }

    // An MCP tool's box, with its switch in Settings > AI off. Known only while
    // the row naming the tool is in view; a box whose row has scrolled off goes
    // by the rules above, as any other box does.
    if (m.mcpTool && !Konsole::autoAnswerMcp()) {
        decline(QStringLiteral("mcp|") + QString::number(m.regionHash),
                QStringLiteral("DECLINE reason=mcp_off variant=") + m.variantId);
        return;
    }

    // One-shot latch per box: fire on the TRANSITION to this matched box, then
    // stay silent until it leaves the screen (the !m.matched path above clears
    // the latch; for Claude Code in this tab, so does the first block of output
    // that leaves no known question on screen -- see setAutoAnswerEnabled) or a
    // genuinely different box appears (-> different regionHash). The one thing
    // the latch lets through: the box answered still here, the same, on the
    // recheck after an answer -- the Enter was lost -- gets Enter again, every
    // check above passed on this screen once more (kAutoAnswerRecheckFirstMs).
    const auto sendAgain = [&]() {
        ++m_aaSent;
        aaSendKeys(QStringLiteral("\r"));
        aaAuditLog(m_session->daemonSessionId().left(8), m.variantId, m.opt1Label, remote, m_aaSent);
        aaRecheckSoon();
    };
    if (m_aaLatchActive && m_aaLatchHash == m.regionHash) {
        if (m_aaRecheckDue) {
            sendAgain();
            return;
        }
        decline(QStringLiteral("latch|") + QString::number(m.regionHash),
                QStringLiteral("DECLINE reason=latched_same_hash variant=") + m.variantId
                    + QStringLiteral(" hash=") + QString::number(m.regionHash));
        return;
    }

    // In a remote login the prompt path may have answered this prompt already,
    // with Enter, before the box's footer was drawn. On the recheck after that
    // Enter, the box whole and still here takes another, latched as a box from then.
    if (remote && !promptSignature.isEmpty() && promptSignature == m_aaLatchSignature
            && !m_aaLatchSignatureFromBox) {
        if (m_aaRecheckDue) {
            m_aaLatchActive = true;
            m_aaLatchHash = m.regionHash;
            m_aaLatchLocal = false;
            m_aaLatchSignatureFromBox = true;
            sendAgain();
            return;
        }
        decline(QStringLiteral("latch|") + QString::number(qHash(promptSignature)),
                QStringLiteral("DECLINE reason=latched_same_prompt variant=") + m.variantId);
        return;
    }

    // A box just drawn may not take keys yet, and the input box gets them
    // instead: it is answered once it has been up for kAutoAnswerFirstMs. A
    // quiet screen starts no scan by then, so a timer does. The wait is the
    // box's own: one drawn in the place of another starts it again, whatever
    // the scans between the two saw.
    if (!m_aaBoxSeen.isValid() || m_aaBoxSeenHash != m.regionHash) {
        m_aaBoxSeen.start();
        m_aaBoxSeenHash = m.regionHash;
    }
    const qint64 wait = Konsole::kAutoAnswerFirstMs - m_aaBoxSeen.elapsed();
    if (wait > 0) {
        if (!m_aaFirstTimer) {
            m_aaFirstTimer = new QTimer(this);
            m_aaFirstTimer->setSingleShot(true);
            connect(m_aaFirstTimer, &QTimer::timeout, this, &KSession::runAutoAnswerScan);
        }
        if (!m_aaFirstTimer->isActive())
            m_aaFirstTimer->start(int(wait));
        return;
    }
    m_aaBoxSeen.invalidate();

    m_aaLatchActive = true;
    m_aaLatchHash = m.regionHash;
    m_aaLatchLocal = !remote;

    // ---- INJECT the answer ------------------------------------------------
    // Every condition has ALREADY been checked above, so reaching here means
    // ALL of: the session is enabled (top-of-function guard); Claude Code runs
    // in the tab, or in a remote login a whole box is drawn at the bottom of the
    // output; a known question is on screen with the cursor at it and the
    // pointer on option 1, which reads exactly its once-only approval ("Yes",
    // never a standing grant); the phrase is on for this session; the box has
    // been up for a moment; and it has not been answered yet (one-shot latch
    // just claimed). Injection only rides that result — it adds no new decision.
    //
    // Send Enter (CR), which takes the option the pointer is on, down THIS
    // session's own PTY via the SAME path a user keystroke takes:
    // KSession::sendText -> Session::sendText -> Vt102Emulation::sendText (a
    // synthetic keypress) -> Emulation::sendData -> _shellProcess (for a daemon
    // session, PersistentPty -> DaemonClient::sendInput => one MSG_INPUT for
    // THIS session id). Not the digit "1", which the box takes too: one sent
    // before the box takes keys is typed into the input box and stays there,
    // where Enter leaves nothing.
    // sendTextSynthetic (aaSendKeys), NOT sendText: a real keypress emits
    // outputFromKeypressEvent() -> ScreenWindow::scrollToEnd(), which re-pins
    // output tracking. Auto-answer fires while the user may be deliberately
    // scrolled back reading history, and using the keypress path yanked them
    // to the bottom on every box. Confirmed in the field: repeated
    // "TRACK 0->1 via=scrollToEnd" transitions, one per auto-answered prompt.
    // The byte sent is identical; only the scroll side effect is dropped.
    aaSendKeys(QStringLiteral("\r"));
    m_aaSent = 1;
    aaRecheckSoon();
    if (remote) {
        m_aaLatchSignature = promptSignature;
        m_aaLatchSignatureFromBox = true;
    }

    // Durable audit of every auto-approval (PERMANENT sink, separate file).
    const QString auditSess = m_session->daemonSessionId().left(8);
    aaAuditLog(auditSess, m.variantId, m.opt1Label, remote);

    os_log(aaLog(),
           "APP-AA fired: variant=%{public}s opt1=%{public}s sent=\"Enter\" qrow=%d lastrow=%d cursor=%d,%d rows=%d",
           m.variantId.toUtf8().constData(),
           m.opt1Label.toUtf8().constData(),
           m.questionRow, m.lastRow, curRow, curCol, int(rows.size()));
}

QString KSession::aaScreenText(QStringList *rows, int *cursorRow)
{
    QStringList lines;
    int screenStart = 0, curRow = -1, curCol = -1;
    m_session->emulation()->readableText(0, lines, screenStart, curRow, curCol);
    if (cursorRow)
        *cursorRow = curRow;
    const QString text = lines.join(QLatin1Char('\n'));
    if (rows)
        *rows = std::move(lines);
    return text;
}

void KSession::runAutoAnswerPromptScan(const QVector<Konsole::AutoAnswerPhrase> &phrases,
                                       const QString &aiName, bool remote)
{
    // The screen as a tool reading the tab gets it, which is what the daemon
    // matches the person's questions against: the visible rows with trailing
    // blanks removed, joined by newlines, no history.
    QStringList rows;
    int cursorRow = -1;
    const QString screen = aaScreenText(&rows, &cursorRow);

    const Konsole::AutoAnswerPromptMatch m = Konsole::matchAutoAnswerPrompt(
        screen, phrases, m_autoAnswerEnabledPhrases);

    // No question on screen: the one answered has gone, so the next may be
    // answered even when it reads the same.
    if (!m.prompt) {
        m_aaLatchSignature.clear();
        return;
    }
    // A question none of this program's phrases is in is its own business (a
    // menu, a choice of model); nothing is written for it. A question one of
    // them is in, when this session has that phrase off, is worth a line, as
    // for Claude Code; so is one whose option 1 is not the phrase's answer
    // (a standing grant moved up, say), with that phrase on. Identifiers only:
    // no screen text goes in a decline line.
    if (m.phraseId.isEmpty()) {
        if (!m.answerNotFirstPhraseId.isEmpty()) {
            aaDeclineLog(QStringLiteral("answer|") + m.answerNotFirstPhraseId,
                         QStringLiteral("DECLINE reason=answer_not_option_1 ai=") + aiName
                             + QStringLiteral(" phraseId=") + m.answerNotFirstPhraseId);
        } else if (!m.unarmedPhraseId.isEmpty()) {
            QStringList armed(m_autoAnswerEnabledPhrases.begin(), m_autoAnswerEnabledPhrases.end());
            armed.sort();
            aaDeclineLog(QStringLiteral("gate|") + m.unarmedPhraseId,
                         QStringLiteral("DECLINE reason=phrase_not_armed ai=") + aiName
                             + QStringLiteral(" phraseId=") + m.unarmedPhraseId
                             + QStringLiteral(" armed=[") + armed.join(QLatin1Char(',')) + QStringLiteral("]"));
        }
        return;
    }
    // Enter takes the pointed option, so only option 1 -- which reads the
    // phrase's own answer, the once-only yes -- is ever taken. The pointer is
    // never moved.
    if (!m.pointerOnFirst) {
        aaDeclineLog(QStringLiteral("pointer|") + QString::number(qHash(m.signature)),
                     QStringLiteral("DECLINE reason=pointer_not_on_option_1 ai=") + aiName
                         + QStringLiteral(" phraseId=") + m.phraseId);
        return;
    }
    // In a remote login the prompt may be old output with the far end's shell
    // line under it: the cursor has to be on it, or below it past blank rows only.
    if (remote && !Konsole::autoAnswerCursorAtPrompt(rows, m.firstRow, m.lastRow, cursorRow, false)) {
        aaDeclineLog(QStringLiteral("cursor|") + QString::number(qHash(m.signature)),
                     QStringLiteral("DECLINE reason=cursor_not_at_prompt ai=") + aiName
                         + QStringLiteral(" phraseId=") + m.phraseId
                         + QStringLiteral(" promptRows=") + QString::number(m.firstRow) + QLatin1Char('-')
                         + QString::number(m.lastRow) + QStringLiteral(" cursorRow=") + QString::number(cursorRow));
        return;
    }
    // Once per prompt: a repaint of the prompt answered reads the same. As for
    // Claude Code's box, the one thing let through: the prompt answered still
    // here, the same, on the recheck after an answer, gets Enter again, every
    // check above passed on this screen once more (kAutoAnswerRecheckFirstMs).
    // With the AI in this tab the cursor was not looked at, as not every program
    // has it at its prompt, so the Enters are counted instead: a prompt quoted
    // in a reply stays, and each would go to the input box under it.
    if (m_aaLatchSignature == m.signature) {
        if (m_aaRecheckDue) {
            if (!remote && m_aaSent >= Konsole::kAutoAnswerPromptTries)
                return;
            ++m_aaSent;
            aaSendKeys(QStringLiteral("\r"));
            aaAuditPromptLog(m_session->daemonSessionId().left(8), aiName, m.phraseId, m.option, m_aaSent);
            aaRecheckSoon();
            return;
        }
        aaDeclineLog(QStringLiteral("latch|") + QString::number(qHash(m.signature)),
                     QStringLiteral("DECLINE reason=latched_same_prompt ai=") + aiName
                         + QStringLiteral(" phraseId=") + m.phraseId);
        return;
    }
    m_aaLatchSignature = m.signature;
    m_aaLatchSignatureFromBox = false;

    // Down this session's own PTY as a synthetic keypress, as the Claude Code
    // path sends its Enter: no scroll side effect for a person reading history.
    aaSendKeys(QStringLiteral("\r"));
    m_aaSent = 1;
    aaRecheckSoon();
    aaAuditPromptLog(m_session->daemonSessionId().left(8), aiName, m.phraseId, m.option);
}

void KSession::aaSendKeys(const QString &keys)
{
    m_session->sendTextSynthetic(keys);
    m_aaKeyAt.start();
}

void KSession::aaRecheckSoon()
{
    if (!m_aaRecheckTimer) {
        m_aaRecheckTimer = new QTimer(this);
        m_aaRecheckTimer->setSingleShot(true);
        // A scan as output starts one, but the one that may answer the prompt
        // latched again: that prompt waits on a quiet screen, with no output
        // to start one. A recheck that sent nothing while a prompt is still
        // latched -- its box half redrawn, its program's name not relayed yet, a
        // phrase off for a while -- comes again; only the latch let go, the
        // prompt gone from the screen, ends them.
        connect(m_aaRecheckTimer, &QTimer::timeout, this, [this]() {
            m_aaRecheckDue = true;
            runAutoAnswerScan();
            m_aaRecheckDue = false;
            if (m_autoAnswerEnabled && !m_aaRecheckTimer->isActive()
                    && (m_aaLatchActive || !m_aaLatchSignature.isEmpty()))
                m_aaRecheckTimer->start(Konsole::kAutoAnswerRecheckMs);
        });
    }
    m_aaRecheckTimer->start(Konsole::autoAnswerRecheckDelayMs(m_aaSent));
}
// ---------------------------------------------------------------------------
// Claude Code's folder-trust question, answered "Yes, I trust this folder" in
// every tab while Settings > AI says so -- those the person opened included,
// whatever auto-approve is set to. Its pointer opens on "No, exit" and the
// dialog takes no digit, so the answer is two keys: a Down, and Return only
// once the look after the Down shows the pointer moved onto the yes. Every
// decision is Konsole::claudeTrustStep's; this only looks and carries it out.
// ---------------------------------------------------------------------------

void Konsole::setAutoAnswerClaudeTrust(bool on)
{
    if (aaClaudeTrust() == on)
        return;
    aaClaudeTrust() = on;
    // One line per change, as setAutoAnswerEnabled writes for a tab: with the
    // switch off nothing else is written, which reads the same as no question.
    // The switch is every session's, hence "all".
    aaAuditState(QStringLiteral("all"), "claudeTrust", on);
    // What a session kept from before is stale either way: a box latched before
    // the switch went off would not be answered once it is on again, and a key
    // waiting for its look would be judged by a window long gone.
    for (KSession *session : aaTrustSessions())
        session->claudeTrustSwitched(on);
}

void KSession::claudeTrustSwitched(bool on)
{
    m_trust = Konsole::ClaudeTrustState();
    if (m_trustDebounce)
        m_trustDebounce->stop();
    // A question already waiting brings no output to start a look: look once now.
    if (on)
        lookForClaudeTrust();
}

void KSession::lookForClaudeTrust()
{
    if (!m_trustDebounce) {
        m_trustDebounce = new QTimer(this);
        m_trustDebounce->setSingleShot(true);
        // As runAutoAnswerScan's: the box is drawn in a burst, then the screen is still.
        m_trustDebounce->setInterval(Konsole::kAutoAnswerSettleMs);
        connect(m_trustDebounce, &QTimer::timeout, this, &KSession::runClaudeTrustScan);
    }
    m_trustDebounce->start();
}

void KSession::lookForClaudeTrustIn(qint64 ms)
{
    QTimer::singleShot(int(qMax<qint64>(ms, 0)), this, [this]() {
        if (aaClaudeTrust())
            lookForClaudeTrust();
    });
}

void KSession::runClaudeTrustScan()
{
    if (!aaClaudeTrust() || !m_session || !m_session->emulation())
        return;

    QVector<QString> rows;
    int curRow = -1, curCol = -1;
    m_session->emulation()->currentScreenSnapshot(rows, curRow, curCol);
    if (rows.isEmpty())
        return;

    Konsole::ClaudeTrustLook look;
    look.box = Konsole::detectClaudeTrustPrompt(rows);
    look.cursorAtBox = look.box.matched
                       && Konsole::autoAnswerCursorAtPrompt(rows, look.box.questionRow, look.box.lastRow,
                                                            curRow, false);
    const Konsole::AutoAnswerAi *ai = Konsole::autoAnswerAiOfProgram(m_session->foregroundProgram());
    look.claudeInTab = ai && ai->claude;
    look.now = aaTrustClockMs();
    look.typedAt = m_trustTypedMs;

    const Konsole::ClaudeTrustStep step = Konsole::claudeTrustStep(m_trust, look);
    m_trust = step.next;

    // Reasons only, as every decline line: no screen text.
    const auto decline = [this](const QString &why) {
        aaDeclineLog(QStringLiteral("trust|") + why,
                     QStringLiteral("DECLINE reason=") + why + QStringLiteral(" variant=claude.trust"));
    };
    // The cursor keys as the program asked for them: Claude Code leaves them in
    // normal mode (no DECCKM in the captured output), but the bytes follow the
    // mode it set, as a key pressed here would.
    const bool appCursorKeys = m_session->emulation()->programAppCursorKeys();
    switch (step.action) {
    case Konsole::ClaudeTrustStep::None:
        return;
    case Konsole::ClaudeTrustStep::Wait:
        lookForClaudeTrustIn(step.waitMs);
        return;
    case Konsole::ClaudeTrustStep::Decline:
        decline(step.reason);
        return;
    case Konsole::ClaudeTrustStep::Down:
        // The look after its redraw decides on Return.
        aaSendKeys(Konsole::claudeTrustKey(false, appCursorKeys));
        return;
    case Konsole::ClaudeTrustStep::Up:
        // The look after its redraw checks the pointer went back.
        aaSendKeys(Konsole::claudeTrustKey(true, appCursorKeys));
        decline(step.reason + QStringLiteral(" up=sent"));
        return;
    case Konsole::ClaudeTrustStep::Return:
        aaSendKeys(QStringLiteral("\r"));
        aaAuditTrustLog(m_session->daemonSessionId().left(8));
        os_log(aaLog(),
               "APP-AA fired: variant=claude.trust sent=\"Down,Enter\" qrow=%d lastrow=%d cursor=%d,%d rows=%d",
               look.box.questionRow, look.box.lastRow, curRow, curCol, int(rows.size()));
        return;
    }
}
