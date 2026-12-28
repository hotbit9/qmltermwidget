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

// Singleton client for communication with the crt-sessiond daemon over a
// Unix domain socket.  All PersistentPty instances share this connection.

#ifndef DAEMONCLIENT_H
#define DAEMONCLIENT_H

#include <QObject>
#include <QLocalSocket>
#include <QByteArray>
#include <QDeadlineTimer>
#include <QHash>
#include <QList>
#include <QPointer>
#include <QSet>
#include <QString>
#include <QTimer>
#include <QVariantList>
#include <QVariantMap>

#include "local_protocol.h"

namespace Konsole {

class PersistentPty;  // forward decl

// Snapshot of a daemon session returned by MSG_LIST_OK.
struct DaemonSessionInfo {
    QByteArray sessionId;   // 36-byte UUID
    bool alive;             // Shell process still running
    uint16_t rows, cols;    // Current terminal dimensions
    QString shell;          // Shell binary path
    QString cwd;            // Initial working directory
    qint64 createdAt;       // Unix timestamp (seconds)
    qint64 detachedAt;      // Unix timestamp, 0 if attached
    bool hasClient;         // Currently attached to a client
};

class DaemonClient : public QObject {
    Q_OBJECT
public:
    static DaemonClient *instance();

    bool connectToDaemon();
    void disconnectFromDaemon();
    bool isConnected() const;
    /// Whether the daemon answered the last connectToDaemon()'s HELLO by
    /// refusing this app's version (MSG_ERROR, ERR_PROTOCOL_ERROR: see
    /// LOCAL_PROTOCOL_VERSION). False after any other outcome, such as no
    /// daemon running.
    bool refusedForVersion() const { return _refusedForVersion; }
    uint32_t negotiatedCapabilities() const;
    /// The second capability word (TLV_CAPS2), 0 when the daemon did not
    /// grant one. CAP2_PANES gates every pane message below,
    /// CAP2_CONTROL_ORIGIN says who asked for a close, and CAP2_APP_TAB_CHECK
    /// which tab a close or a split was judged in -- taken only along with
    /// both of the others, as the daemon grants it -- and CAP2_ORCHESTRATOR
    /// whose AI tool asked, taken only along with that. CAP2_PANE_ARRANGE gates
    /// swapping panes and turning a split, taken only along with CAP2_PANES
    /// and CAP2_APP_TAB_CHECK, and CAP2_PANE_SIZE moving a divider and
    /// CAP2_PROFILES profile requests, each taken only along with
    /// CAP2_PANE_ARRANGE. CAP2_PANE_AI_RESUME, CAP2_PANE_AI_ASK and
    /// CAP2_CLOSED_TABS each gate one thing remote clients are shown and the
    /// requests they make about it: a pane's AI session, the question a pane
    /// asks about a new one, the Recently Closed list. CAP2_CLOSED_TAB_DELETE
    /// gates removing an entry of that list, taken only along with
    /// CAP2_CLOSED_TABS.
    uint32_t negotiatedCapabilities2() const;

    /// 36 characters of lowercase hex and dashes in uuid form: what the daemon
    /// takes as a tab id or a session id.
    static bool isLowercaseUuid(const QString &id);

    // Session management
    void registerSession(const QByteArray &uuid, PersistentPty *pty);
    void unregisterSession(const QByteArray &uuid);

    // Protocol messages (async)
    // createdAt (UNIX seconds): when non-zero, appended as an optional trailing
    // [8B created_at] so the daemon preserves a restored session's ORIGINAL
    // creation time. 0 (the default) omits the trailer → daemon stamps now.
    void sendCreate(PersistentPty *pty, const QString &shell, const QStringList &args,
                    const QStringList &env, const QString &cwd,
                    uint16_t rows, uint16_t cols, qint64 createdAt = 0);
    // Atomic CREATE variant that pushes pre-captured scrollback bytes into the
    // daemon's session ring before the main loop polls the PTY. Used on app
    // relaunch when the saved session's UUID is no longer known to the daemon
    // and the local client needs to push its locally-decrypted history so
    // any remote client sees it on ATTACH. createdAt as for sendCreate().
    void sendCreateWithScrollback(PersistentPty *pty, const QString &shell,
                                  const QStringList &args, const QStringList &env,
                                  const QString &cwd, uint16_t rows, uint16_t cols,
                                  const QByteArray &scrollback,
                                  qint64 createdAt = 0);
    void sendAttach(const QByteArray &uuid);
    void sendDetach(const QByteArray &uuid);
    void sendDestroy(const QByteArray &uuid);
    void sendInput(const QByteArray &uuid, const char *data, int len);
    void sendResize(const QByteArray &uuid, uint16_t rows, uint16_t cols);
    void sendSignal(const QByteArray &uuid, int signal);
    void sendPing();
    void sendSetTermios(const QByteArray &uuid,
                        uint32_t iflag, uint32_t oflag,
                        uint32_t cflag, uint32_t lflag,
                        uint8_t verase, bool flowControl, bool utf8);
    void sendFgProcessQuery(const QByteArray &uuid);
    void sendList();
    void sendPairingCodeRequest();
    void sendRemoteStatusRequest();
    void sendRemoteClientsRequest();
    void sendDisconnectClient(int clientFd);
    void sendPairedDevicesRequest();
    void sendRevokeDevice(const QString &deviceId);
    /// The name the person gives a paired device on this Mac (MSG_DEVICE_RENAME),
    /// as the daemon takes it (auth_custom_name_valid); empty gives it back its
    /// own. The daemon answers with the paired devices again.
    void sendDeviceRename(const QString &deviceId, const QString &name);
    void sendColorScheme(const QByteArray &uuid, const QByteArray &colorData);
    void sendFontInfo(const QByteArray &uuid, const QByteArray &fontData);
    void sendFontData(const QByteArray &uuid, const QByteArray &fontData);
    void sendFontHash(const QByteArray &uuid, const QByteArray &hashData);
    void sendCursorSettings(const QByteArray &uuid, const QByteArray &cursorData);
    void sendCursorVisibility(const QByteArray &uuid, const QByteArray &visData);
    /// Per-session runtime state (MSG_SESSION_RUNTIME_STATE). flags bit0 =
    /// alternate screen active. Capability-gated by the caller.
    void sendSessionRuntimeState(const QByteArray &uuid, quint8 flags);
    /// `paneBlock` is a block from paneBlock(), sent after the founder trailer
    /// only when the window trailers go out and the daemon granted CAP2_PANES.
    /// Returns 0 when nothing was sent, 1 when the META went out without the
    /// block, 2 when it went out with it. `frameRgb`, the frame's color as the
    /// app draws it, 3 bytes R, G, B, goes last and only with the block:
    /// anything after the block is ignored by every daemon that takes one.
    int sendSessionMeta(const QByteArray &uuid, uint32_t windowId,
                        uint16_t tabIndex, const QString &customTitle,
                        const QString &customWindowTitle,
                        const QString &displayTitle = QString(),
                        uint8_t fgR = 0, uint8_t fgG = 0, uint8_t fgB = 0,
                        uint8_t bgR = 0, uint8_t bgG = 0, uint8_t bgB = 0,
                        const QByteArray &windowUuid = QByteArray(),
                        const QByteArray &windowFounder = QByteArray(),
                        const QByteArray &paneBlock = QByteArray(),
                        const QByteArray &frameRgb = QByteArray());
    /// A META pane block, without its length: [36B tab id][2B index][2B count]
    /// [2B len][place][2B len][name][2B len][automatic title][1B flags], flags
    /// PANE_BLOCK_MAIN for the tab's main pane and, for its Orchestrator, who made
    /// it that: PANE_BLOCK_ORCHESTRATOR for `orchestrator` "person" and
    /// PANE_BLOCK_ORCHESTRATOR_BY_AI for "ai". Empty when the
    /// daemon would drop it: a tab id that is not a lowercase uuid, a count of
    /// 0 or over PANE_COUNT_MAX, or an index past the count. A place outside
    /// a-z and '-', or longer than PANE_PLACE_MAX, is sent empty, as is any
    /// place of a one-pane tab; the two texts are cut to PANE_NAME_MAX bytes at
    /// a character boundary.
    static QByteArray paneBlock(const QString &tabId, int index, int count, const QString &place,
                                const QString &name, const QString &autoTitle, bool main = false,
                                const QString &orchestrator = QString());
    void sendProfileList(const QByteArray &data);
    void sendProfileIndex(const QByteArray &uuid, uint16_t index);
    // Per-session auto-answer permission policy. Gated on CAP_AUTO_ANSWER_POLICY
    // (silently no-ops against an older daemon that lacks the dispatch case).
    void sendAutoAnswerPolicy(const QByteArray &uuid, bool enabled);
    void sendAutoAnswerPhrases(const QByteArray &data);
    /// Shared note preferences (MSG_NOTE_PREFS); see NOTE_PREF_CONFIRM_DELETE.
    /// Gated on CAP_NOTE_PREFS.
    void sendNotePrefs(quint8 flags);
    /// What the person allows AI tools to do in other tabs (TAB_PREF_*), and how
    /// long a tab given work stays quiet before its AI tool is told, in seconds
    /// (0: never; sent only to a daemon that granted CAP2_QUIET_NOTICE). The Mac
    /// is authoritative: send it on every connect and every change.
    void sendTabPrefs(quint8 flags, quint16 quietSeconds);
    /// The person's list of questions an AI tool may answer (MSG_TAB_RULES), as
    /// its payload. Authoritative like the preferences; gated on CAP_TAB_RULES.
    void sendTabRules(const QByteArray &payload);
    /// The same list whole, unticked rows and ids too (MSG_TAB_RULE_LIST), as its
    /// payload, for paired devices to show. Gated on CAP_TAB_RULES.
    void sendTabRuleList(const QByteArray &payload);

    /// Answer a tabOpenRequested(). `status` is a TabOpenStatus; `sessionId` is
    /// the new tab's daemon session, required for TAB_OPEN_OK and ignored
    /// otherwise. Sending nothing is also an answer -- the daemon tells the
    /// caller the outcome is unknown once its deadline passes -- which is what
    /// the app does when the tab opened but has no session id yet. `tabId`, the
    /// new tab's id, goes out only to a daemon that granted CAP2_PANES; an older
    /// one drops an answer of any other size.
    void sendTabOpenResponse(quint32 requestId, quint8 status, const QString &sessionId,
                             const QString &tabId = QString());
    /// Answer a paneOpenRequested(): `sessionId` is the new pane's session and
    /// `tabId` its tab, both required for TAB_OPEN_OK and NULs otherwise.
    /// Returns false when nothing was sent (no connection, no CAP2_PANES).
    bool sendPaneOpenResponse(quint32 requestId, quint8 status, const QString &sessionId,
                              const QString &tabId);
    /// Answer a paneArrangeRequested() with a PaneArrangeStatus. Returns false
    /// when nothing was sent (no connection, no CAP2_PANE_ARRANGE).
    bool sendPaneArrangeResponse(quint32 requestId, quint8 status);
    /// Answer a tabActionRequested() with a TabActionStatus and its result: on
    /// TAB_ACTION_OK what the action gives, otherwise
    /// {"error": why}, which says CRT Plus could not do it when the result has
    /// no "error" text. A status the app may not give goes as
    /// TAB_ACTION_FAILED, and a result over TAB_ACTION_MAX_RESULT bytes of JSON
    /// as TAB_ACTION_FAILED {"error": "result too large"}. Returns false when
    /// nothing was sent: no connection, no CAP2_TAB_ACTION, or no request of
    /// that id waiting on this connection.
    bool sendTabActionResponse(quint32 requestId, quint8 status, const QVariantMap &result);
    /// Answer a profileRequested() with a ProfileStatus and the text the AI
    /// tool reads, cut to PROFILE_TEXT_MAX bytes of UTF-8 between two
    /// characters. Returns false when nothing was sent (no connection, no
    /// CAP2_PROFILES).
    bool sendProfileResponse(quint32 requestId, quint8 status, const QString &text);
    /// Answer a browserRequested() with a BrowserStatus and its result: on
    /// BROWSER_OK what the action gives,
    /// otherwise {"error": why}, which says CRT Plus could not do it when the
    /// result has no "error" text. A status past BROWSER_REFUSED goes as
    /// BROWSER_FAILED, and a result over BROWSER_MAX_RESULT bytes of JSON as
    /// BROWSER_FAILED {"error": "result too large"}. Returns false when nothing
    /// was sent: no connection, no CAP2_BROWSER, or no request of that id
    /// waiting on this connection -- answered already, never asked here, or
    /// past the daemon's deadline for it.
    bool sendBrowserResponse(quint32 requestId, quint8 status, const QVariantMap &result);
    /// CRT Plus's own notice to the AI tool of `sessionId` (MSG_TAB_NOTICE): it
    /// goes into that session's inbox as a message from CRT Plus, and the nudge
    /// announces it. `text`: 1 to TAB_MSG_MAX bytes of UTF-8, newline and tab
    /// the only control characters. Returns false when nothing was sent: no
    /// connection, a daemon that did not grant CAP2_APP_NOTICE, or text out of
    /// those bounds. Nothing answers it.
    bool sendTabNotice(const QString &sessionId, const QString &text);
    /// Tell the daemon that a CLOSE_TAB or CLOSE_PANE it sent for `sessionId`
    /// was not carried out, and why (WINDOW_CONTROL_REFUSED_*): the AI tool
    /// that asked hears it at once. Returns false when nothing was sent (no
    /// connection, no CAP2_CONTROL_ORIGIN, or `sessionId` not a session id).
    bool sendWindowControlRefused(quint8 action, const QString &sessionId, quint8 reason);

    /// Answer a tabReadRequested(). `text` is UTF-8 and at most
    /// TAB_READ_MAX_TEXT bytes; `screenStart` says how many of its lines come
    /// before the visible screen. The cursor is on the visible screen, or
    /// TAB_READ_NO_CURSOR.
    void sendTabReadResponse(quint32 requestId, quint8 status, quint16 screenStart,
                             quint16 cursorRow, quint16 cursorCol, const QByteArray &text);

    /// The person's answer to a tabHandoverAsked(). Sent only for an ask that
    /// came on this connection and has not ended: after a reconnect the same
    /// number can name another ask. Returns false when nothing was sent.
    bool sendTabHandoverAnswer(quint32 askId, bool allow);
    /// Take a handed-over tab back from the tab it was handed to. Sent only for
    /// a tab the last tabHandoverState() on this connection listed; answered by
    /// the next one. Returns false when nothing was sent.
    bool sendTabHandoverRevoke(const QString &targetSessionId);

    /// Have an ask of the app's own shown on remote clients too
    /// (CAP3_PANE_ASKS): an AI tool wants a browser, simulator or editor pane,
    /// or a device another one holds. `ask` holds askId, a number of the app's
    /// that no other of its asks has, secondsLeft, kind (an AppAskKind),
    /// askerSession, askerTitle, askerAi, targetTitle, reason, held, showing,
    /// holderAi and holderTitle; a text too long for the protocol is cut.
    /// Answered by paneAskAnswered(), when someone answers it there. End each
    /// with sendPaneAskDone(). Returns false when nothing was sent: not
    /// connected, a daemon without the bit, an ask it would refuse, or one told
    /// on this connection already.
    bool sendPaneAsk(const QVariantMap &ask);
    /// That ask is over, whoever answered it, or it ended unanswered;
    /// `outcome` is a TabHandoverOutcome. Sent only for one told on this
    /// connection and not ended yet. Returns false when nothing was sent.
    bool sendPaneAskDone(quint32 askId, quint8 outcome);

    /// What remote clients are shown, each a whole payload: a pane's
    /// MSG_PANE_AI_SESSION, a pane's MSG_PANE_AI_ASK, the
    /// MSG_CLOSED_TABS list. Each goes only to a daemon that granted its bit
    /// (CAP2_PANE_AI_RESUME, CAP2_PANE_AI_ASK, CAP2_CLOSED_TABS: an older one
    /// answers an unknown message type with ERR_PROTOCOL_ERROR), and only when
    /// it differs from the last one sent on this connection for the same pane,
    /// or the last list, so a caller may publish on every change and again on
    /// every connect. What was sent goes with the connection, and a pane's when
    /// its session is unregistered. Returns false when nothing was sent: no
    /// connection, the bit not granted, a payload too short to hold its session
    /// id and flags (or present byte) or its count, a session id that is not a
    /// lowercase uuid, or the payload last sent.
    bool sendPaneAiSession(const QByteArray &payload);
    bool sendPaneAiAsk(const QByteArray &payload);
    bool sendClosedTabs(const QByteArray &payload);
    /// The MSG_BROWSER_PANES list and the MSG_WEB_SETTINGS, each a whole
    /// payload, sent as sendClosedTabs() sends its list: only to a daemon that
    /// granted CAP2_REMOTE_BROWSER, and only when it differs from the last one
    /// sent on this connection. Returns false when nothing was sent: no
    /// connection, the bit not granted, a payload shorter than a count or than
    /// WEB_SETTINGS_MIN, or the payload last sent.
    bool sendBrowserPanes(const QByteArray &payload);
    bool sendWebSettings(const QByteArray &payload);
    /// The MSG_BROWSING_DATA, a whole payload, sent as sendBrowserPanes()
    /// sends its list: only to a daemon that granted CAP2_REMOTE_BROWSING, and
    /// only when it differs from the last one sent on this connection. Returns
    /// false when nothing was sent: no connection, the bit not granted, a
    /// payload shorter than its two counts, or the payload last sent.
    bool sendBrowsingData(const QByteArray &payload);
    /// One MSG_CHAT_FEED: [36B session_id][1B kind][4B epoch][4B seq][json].
    /// False when nothing was sent: no connection, CAP2_CHAT_FEED not granted,
    /// `sessionId` no session's id, no such kind, or no json or too much of it.
    bool sendChatFeed(const QString &sessionId, quint8 kind, quint32 epoch, quint32 seq, const QByteArray &json);
    /// Answer a paneAiResumeRequested(), paneAiAnswerRequested(),
    /// closedTabReopenRequested(), closedTabDeleteRequested(),
    /// remoteBrowserRequested() or remoteBrowsingRequested() with a
    /// RemoteActionStatus; one the protocol does not have goes as
    /// REMOTE_ACTION_UNKNOWN. Sent only for a request that came on this
    /// connection and has no answer yet: after a reconnect the same number
    /// can name another request. Returns false when nothing was sent.
    bool sendRemoteActionResp(quint32 requestId, quint8 status);

    /// Session / window note. `expectedRev` is the revision the caller believes
    /// it is replacing; pass NOTE_REV_ANY for a blind write. The daemon always
    /// answers with sessionNoteReceived(), including on a refusal, and pushes
    /// the same signal when another client changes a note.
    /// Returns false when nothing was sent -- no connection, no capability, or
    /// an oversized note. The caller is holding the user's only copy at that
    /// point, so a silent void return loses it.
    /// NOTE_SCOPE_TAB and NOTE_OP_TAB_ADOPT go out only with CAP2_PANES.
    bool sendSessionNote(const QByteArray &uuid, quint8 op, quint8 scope,
                         quint32 expectedRev, const QString &text,
                         quint32 requestId);
    /// NOTE_OP_TAB_ADOPT: give tab `tabId` the note of the first of `sources`
    /// (session ids, in order of preference) that has one, unless the tab has
    /// a note record already. Repeats are dropped. Returns false, sending
    /// nothing, without CAP2_PANES, for a tab id or a source that is not a
    /// lowercase uuid, or for no sources or more than TAB_ADOPT_MAX_SOURCES.
    bool sendTabAdopt(const QString &tabId, const QStringList &sources, quint32 requestId);
    /// Hold back each NOTE_OP_MIGRATE from one of these sources (session ids,
    /// as its text names them) until a later call leaves its source out: a
    /// tab is taking that source's note (NOTE_OP_TAB_ADOPT), and a migration
    /// that reached the daemon first would leave the note in both. Held
    /// requests count as sent, go out in order once let go, and go with the
    /// connection: their panes send their own again on the next one.
    void setHeldNoteSources(const QSet<QString> &sources);

    void sendAutoAnswerSessionPhrases(const QByteArray &uuid, quint32 listVersion,
                                      const QStringList &phraseIds);
    void sendRestoreSessionControl(const QByteArray &uuid);

    // Send a claude transcript fingerprint to the daemon (reply to
    // MSG_REQUEST_FINGERPRINT). @p fingerprint is the already-built fingerprint
    // blob (distinctive normalized conversation lines, one per '\n'). The wire
    // payload is [36B session_id][2B len LE][fingerprint]. No-op if disconnected.
    void sendTranscriptFingerprint(const QByteArray &uuid,
                                   const QByteArray &fingerprint);

    // Build a transcript fingerprint from rendered conversation text. Picks
    // several DISTINCTIVE lines from the conversation body (skips TUI chrome /
    // input box / box-drawing). A NORMALIZED copy (lowercase, whitespace-collapsed)
    // is used ONLY to judge distinctiveness (>= 40 chars) and to de-dup repeated
    // frames; the bytes actually placed on the wire are the RAW (un-lowered,
    // un-folded) line text so they go through the daemon's single canonical
    // normalizer IDENTICALLY to the candidate corpus
    // — Qt's Unicode-aware folding would otherwise diverge from the daemon's
    // ASCII-only normalizer on non-ASCII bytes and silently break the match.
    // Lines are joined with '\n'. Returns an empty QByteArray if no distinctive
    // line is found. Static + pure so it is unit-testable and has no
    // daemon-connection dependency.
    static QByteArray buildTranscriptFingerprint(const QString &renderedText);

    // Mac-authoritative scrollback push: sends MSG_PUSH_SCROLLBACK_AUTH to the
    // daemon for fanout to attached REMOTE clients. @p kind is one of
    // RENDERED_PUSH_KIND_SNAPSHOT / RENDERED_PUSH_KIND_DELTA_APPEND. @p epoch
    // and @p sequence are the push counters (LE on the wire). @p appliesAfterOutputSeq
    // is the cumulative MSG_OUTPUT byte count Mac has digested for this
    // session at the moment the push was prepared. @p renderedBody is the
    // already-serialized cell payload (header + rows) from
    // Session::captureRenderedScrollback / captureAppendedRows. No-op if
    // the daemon isn't connected or the daemon hasn't advertised
    // CAP_AUTHORITATIVE_SCROLLBACK in its capabilities.
    void sendAuthoritativeScrollbackPush(const QByteArray &uuid,
                                         uint8_t kind,
                                         uint64_t epoch,
                                         uint64_t sequence,
                                         uint64_t appliesAfterOutputSeq,
                                         const QByteArray &renderedBody);

    // Mac-authoritative active-screen seed. @p data is the full
    // MSG_PUSH_ACTIVE_SCREEN_SEED_AUTH payload, including session_id.
    // No-op if disconnected or the daemon has not advertised
    // CAP_AUTHORITATIVE_SCROLLBACK.
    void sendActiveScreenSeed(const QByteArray &data);

    // Clear History of session @p uuid: its replay holds only @p screen, the
    // bytes that draw its screen, and the output sent after the @p drawn
    // bytes of it the screen shows, from then on. False, sending nothing, when
    // disconnected or the daemon has not granted CAP2_CLEAR_HISTORY.
    bool sendClearHistory(const QByteArray &uuid, uint64_t drawn, const QByteArray &screen);

    // Trigger reconnection after sleep/wake or unexpected disconnect.
    // Safe to call multiple times — no-op if already connected or retrying.
    void reconnect();

signals:
    void connected();
    void disconnected();
    void reconnected();
    /// Another client changed a shared note preference (MSG_NOTE_PREFS flags).
    void notePrefsReceived(quint8 flags);
    /// A paired device asked to turn one switch of MSG_TAB_PREFS on or off
    /// (MSG_TAB_PREF_SET). `pref` is one TAB_PREF_* bit; `deviceName` is the
    /// device's name, possibly empty. The app answers by sending its switches
    /// again, whether or not it made the change.
    void tabPrefChangeRequested(quint8 pref, bool on, const QString &deviceName);
    /// A paired device asked to tick or untick the row of MSG_TAB_RULE_LIST
    /// with this id (MSG_TAB_RULE_SET). `deviceName` may be empty. The app
    /// answers by sending that list again, whether or not it made the change.
    void tabRuleChangeRequested(const QString &id, bool on, const QString &deviceName);
    /// A paired device asked to turn the default of the trigger phrase with
    /// this id on or off (MSG_AUTO_ANSWER_PHRASE_SET). `deviceName` may be
    /// empty. The app answers a change with its phrases, sent as after any
    /// change, and does not answer a request that changes nothing.
    void autoAnswerPhraseChangeRequested(const QString &id, bool on, const QString &deviceName);
    void connectionError(const QString &msg);
    void listResult(const QList<DaemonSessionInfo> &sessions);
    void pairingCodeReceived(const QString &code, qint64 expiresAt);
    void remoteStatusReceived(bool enabled, int remoteClientCount);
    void remoteClientsReceived(const QVariantList &clients);
    /// Each as {deviceId, deviceName -- the name the Mac shows --, ownName -- the
    /// one the device gave itself --, customName -- the one the person gave it
    /// on this Mac, empty for none --, pairedAt, lastSeen, connected,
    /// connectedSince, attachedSessions, fd}.
    void pairedDevicesReceived(const QVariantList &devices);
    /// Follows every pairedDevicesReceived: how far the daemon's saved list
    /// lags it. `state` is a PairedStoreState, `error` why the last save failed
    /// (empty while none has), and `unsavedRevocations` the devices revoked --
    /// refused already -- that the saved list still holds, as {deviceId,
    /// deviceName}. A daemon that does not say gives PAIRED_STORE_SAVED and none.
    void pairedDevicesStoreReceived(int state, const QString &error,
                                    const QVariantList &unsavedRevocations);
    void pairingUsed();
    /// Follows pairingUsed when the device that used the code is not paired:
    /// `outcome` is a PairingOutcome, `error` why the save failed (may be empty).
    void pairingFailed(int outcome, const QString &deviceName, const QString &error);
    void profileSelectRequested(const QString &sessionId, int profileIndex, quint32 listVersion);
    void sessionMetaReceived(const QString &sessionId, const QString &customTitle, const QString &customWindowTitle);
    /// A remote client named the pane of `sessionId` (MSG_PANE_RENAME), at
    /// most PANE_NAME_MAX bytes of UTF-8; empty gives it its automatic name back.
    void paneRenameRequested(const QString &sessionId, const QString &name);
    /// A remote client asked to split the pane of `sessionId` (MSG_PANE_SPLIT).
    /// `direction` is the wire's PANE_SPLIT_* byte, unchecked. Nothing answers.
    void paneSplitRequested(const QString &sessionId, quint8 direction);
    /// A remote client asked to resume the AI session the pane of `sessionId`
    /// holds (MSG_PANE_AI_RESUME, CAP2_PANE_AI_RESUME only). `choice` is a
    /// PANE_AI_RESUME_* value, `aiId` the session's id as the client showed it.
    /// Only a request that reads whole comes here: request id not 0, a
    /// lowercase uuid, a choice the protocol has, an ai id of 1..TAB_AI_ID_MAX
    /// bytes of printable ASCII without a space; any other reaches nobody, and
    /// the client hears REMOTE_ACTION_UNKNOWN at the daemon's deadline. Every
    /// request must be answered with sendRemoteActionResp().
    void paneAiResumeRequested(quint32 requestId, const QString &sessionId, quint8 choice,
                               const QString &aiId);
    /// A remote client answered the question the pane of `sessionId` asks
    /// (MSG_PANE_AI_ANSWER, CAP2_PANE_AI_ASK only): `update` takes the new
    /// session, which the client showed as `aiId`; otherwise the new AI is
    /// asked to quit. Checked and answered as paneAiResumeRequested().
    void paneAiAnswerRequested(quint32 requestId, const QString &sessionId, bool update,
                               const QString &aiId);
    /// A remote client asked to reopen the entry `closedId`, a lowercase uuid,
    /// of the Recently Closed list (MSG_CLOSED_TAB_REOPEN, CAP2_CLOSED_TABS
    /// only). Checked and answered as paneAiResumeRequested().
    void closedTabReopenRequested(quint32 requestId, const QString &closedId);
    /// A remote client asked to remove the entry `closedId` of that list for
    /// good (MSG_CLOSED_TAB_DELETE, CAP2_CLOSED_TAB_DELETE only). Checked and
    /// answered as paneAiResumeRequested().
    void closedTabDeleteRequested(quint32 requestId, const QString &closedId);
    /// A remote client asked to open, navigate or close a browser pane
    /// (MSG_REMOTE_BROWSER_REQ, CAP2_REMOTE_BROWSER only). `action` is a
    /// RemoteBrowserAction; `sessionId` is a lowercase uuid for
    /// REMOTE_BROWSER_OPEN and "" otherwise, `browserId` the other way round;
    /// `url` is a remote_browser_url_ok() address, or "" for an OPEN without
    /// one and for a CLOSE. Checked and answered as paneAiResumeRequested().
    void remoteBrowserRequested(quint32 requestId, quint8 action, const QString &sessionId,
                                const QString &browserId, const QString &url);
    /// A remote client asked to change the app's bookmarks
    /// (MSG_REMOTE_BROWSING_REQ, CAP2_REMOTE_BROWSING only). `op` is a
    /// RemoteBrowsingOp, and each field is as that op takes it, else empty
    /// (`index` 0): `id` and `folderId` 1 to BROWSING_ID_MAX of [0-9A-Za-z_-],
    /// `index` a place in the folder or BROWSING_INDEX_END for the end,
    /// `text` at most TAB_LIST_TEXT_MAX bytes of UTF-8 without a control byte,
    /// `url` a remote_browser_url_ok() address. Checked and answered as
    /// paneAiResumeRequested().
    void remoteBrowsingRequested(quint32 requestId, quint8 op, const QString &id, const QString &folderId,
                                 quint16 index, const QString &text, const QString &url);
    /// A pane's chat on remote clients (CAP2_CHAT_FEED only): one shows it, or
    /// asks for it afresh; none shows it any more; one asks for `action` in it,
    /// answered as paneAiResumeRequested(). `json` is UTF-8, not read here.
    void chatOpenRequested(const QString &sessionId, const QString &json);
    void chatCloseRequested(const QString &sessionId);
    void chatActionRequested(quint32 requestId, const QString &sessionId, int action, const QString &json);
    /// A client asked for this session's tab to sit at `tabIndex` within
    /// `windowId`. Separate from sessionMetaReceived so the rename path keeps
    /// its existing signature and cannot be disturbed by layout traffic.
    void sessionTabPositionReceived(const QString &sessionId, quint32 windowId, quint16 tabIndex);
    /// `origin`: who asked for a CLOSE_TAB or CLOSE_PANE (WindowControlOrigin),
    /// from a daemon that granted CAP2_CONTROL_ORIGIN; 0 from any other, and for
    /// every other action. `expectedTabId`: the tab the daemon judged a close
    /// of `targetSessionId` in, from a daemon that granted CAP2_APP_TAB_CHECK,
    /// to be carried out only while that session is in that tab; empty when
    /// there is nothing to check (the daemon sent NULs, or it does not check).
    /// Anything else is passed on as it came, and is no tab's id.
    /// `requesterSessionId`: the tab whose AI tool asked for a close of
    /// `targetSessionId`, from a daemon that granted CAP2_ORCHESTRATOR; empty for
    /// one in no tab, for a person, and from any other daemon.
    void windowControlRequested(quint8 action, quint32 targetWindowId, quint16 targetTabIndex,
                                const QString &targetSessionId = QString(), quint8 origin = 0,
                                const QString &expectedTabId = QString(),
                                const QString &requesterSessionId = QString());
    /// A helper (crtplus, run by an AI tool in a tab) asked for a new tab.
    /// `originSessionId` names the tab it is running in, or one it named, whose
    /// window the new tab belongs in; `folder` and `command` may be empty,
    /// meaning the defaults a tab opened by hand would get, and `title` names the
    /// tab (empty lets it name itself). `requesterSessionId`: as for
    /// windowControlRequested(). Every request must be answered with
    /// sendTabOpenResponse(), or the caller waits out the daemon's deadline.
    void tabOpenRequested(quint32 requestId, const QString &originSessionId,
                          const QString &folder, const QString &command,
                          const QString &title, const QString &requesterSessionId);
    /// A helper asked for a new pane beside the pane running `paneSessionId`
    /// (MSG_PANE_OPEN_REQ, CAP2_PANES only). `direction` is the wire's
    /// PANE_SPLIT_* byte, unchecked; `folder`, `command` and `name` may be
    /// empty. `expectedTabId`: the tab the daemon judged the split in, and
    /// `requesterSessionId` whose AI tool asked, as for windowControlRequested().
    /// Every request must be answered with sendPaneOpenResponse().
    void paneOpenRequested(quint32 requestId, const QString &paneSessionId, quint8 direction,
                           const QString &folder, const QString &command, const QString &name,
                           const QString &expectedTabId, const QString &requesterSessionId);
    /// A helper asked to rearrange panes (MSG_PANE_ARRANGE_REQ,
    /// CAP2_PANE_ARRANGE only). `op` is the wire's PANE_ARRANGE_* byte,
    /// unchecked: SWAP trades the panes running `paneSessionId` and
    /// `otherSessionId`, ROTATE turns the parent split of the pane running
    /// `paneSessionId`, SIZE gives that pane's side of a split `percent` % of
    /// it, the split `axis` (PANE_SIZE_AXIS_*) names. `otherSessionId` and
    /// `expectedTabId` (the tab the daemon has for that pane) are empty for the
    /// NULs that mean none, `otherSessionId` always for a SIZE. `percent` and
    /// `axis` are a SIZE's as sent, unchecked, and 0 for the other ops and for a
    /// SIZE from a daemon that did not grant CAP2_PANE_SIZE. Every request must
    /// be answered with sendPaneArrangeResponse().
    void paneArrangeRequested(quint32 requestId, quint8 op, const QString &paneSessionId,
                              const QString &otherSessionId, const QString &expectedTabId, quint8 percent,
                              quint8 axis);
    /// An AI tool asked for an action on a tab or a pane (MSG_TAB_ACTION_REQ,
    /// CAP2_TAB_ACTION only). `requester`: the session of the tab the tool runs
    /// in, as the daemon found it, empty for a tool in no tab. `target`: the
    /// pane acted on; `tabId`: its tab as the tab list shows it. `facts`: the
    /// daemon's TAB_ACTION_FACT_* bits, whose the target is; `paneIds`: every
    /// pane of that tab the daemon judged them on. `action`: the wire's
    /// TabAction byte, unchecked. `timeoutMs`: how long the app may take.
    /// `args`: the request's JSON object. A request whose fields do not hold
    /// is answered TAB_ACTION_REFUSED before it gets here. Every request must
    /// be answered with sendTabActionResponse().
    void tabActionRequested(quint32 requestId, const QString &requester, const QString &target,
                            const QString &tabId, int facts, const QStringList &paneIds, int action, int timeoutMs,
                            const QVariantMap &args);
    /// A helper asked about profiles or how panes look (MSG_PROFILE_REQ,
    /// CAP2_PROFILES only). `op` and `scope` are the wire's PROFILE_OP_* and
    /// PROFILE_SCOPE_* bytes, unchecked. `tabId` and `paneId` are the target as
    /// the helper named it, empty for the NULs that mean none; `paneIds` every
    /// pane the daemon checked for it. `name`, `other` and `settings` are the
    /// bytes as sent, unchecked. Every request must be answered with
    /// sendProfileResponse().
    void profileRequested(quint32 requestId, quint8 op, quint8 scope, const QString &tabId,
                          const QString &paneId, const QStringList &paneIds, const QByteArray &name,
                          const QByteArray &other, const QByteArray &settings);
    /// An AI tool asked for an action in a browser pane (MSG_BROWSER_REQ,
    /// CAP2_BROWSER only). `requester`: the session of the tab the tool runs
    /// in, as the daemon found it. `browserId`: the browser pane the tool
    /// named, empty for the NULs that mean the one meant. `action`: the wire's
    /// BrowserAction byte, unchecked. `timeoutMs`: how long the app may take,
    /// 1 to BROWSER_MAX_TIMEOUT_MS. `args`: the request's JSON object. A
    /// request whose fields do not hold is answered BROWSER_REFUSED before it
    /// gets here. Every request must be answered with sendBrowserResponse().
    void browserRequested(quint32 requestId, const QString &requester, const QString &browserId, int action,
                          int timeoutMs, const QVariantMap &args);
    /// A helper asked to read a session's screen, with `historyLines` lines of
    /// scrollback above it. Routed to the KSession showing that session, which
    /// answers with sendTabReadResponse(). Only emitted for a session this client
    /// has registered; any other is answered "not shown" before it gets here.
    /// `acknowledge` (MSG_TAB_READ_ACK_REQ): the tab's owner also asks for its
    /// attention badge to be cleared, unless a question is on the screen.
    void tabReadRequested(quint32 requestId, const QString &sessionId, int historyLines,
                          bool acknowledge);
    /// An AI tool in one tab asks for another tab (MSG_TAB_HANDOVER_ASK). `ask`
    /// holds askId, secondsLeft, askerSession, targetSession, askerTitle,
    /// askerAi, targetTitle, targetCommand, targetFolder and reason. The texts
    /// are the tabs' and the AI's own words: draw them as plain text. Answer
    /// with sendTabHandoverAnswer(); every ask ends with tabHandoverDone(),
    /// whoever answered it.
    void tabHandoverAsked(const QVariantMap &ask);
    /// The ask ended (MSG_TAB_HANDOVER_DONE); `outcome` is a TabHandoverOutcome.
    void tabHandoverDone(quint32 askId, quint8 outcome);
    /// A person answered an ask of sendPaneAsk() on a remote client
    /// (MSG_TAB_HANDOVER_ANSWER). It ends nothing: the app decides, unless the
    /// ask has ended meanwhile, and says how it ended with sendPaneAskDone().
    void paneAskAnswered(quint32 askId, bool allow);
    /// A Claude Code turn that hooks report began (`busy`) or ended in
    /// `sessionId` (MSG_TAB_TURN, CAP2_APP_NOTICE only); after each handshake,
    /// once for each turn under way then.
    void sessionTurn(const QString &sessionId, bool busy);
    /// Claude Code compacted its conversation in the middle of a turn in
    /// `sessionId` (MSG_TAB_COMPACT, CAP2_ORCHESTRATOR only), at `unixMs`: by
    /// itself (`automatic`) or for the person's /compact, from `before` to
    /// `after` tokens, 0 for those not told; `reminded` when the pane is its
    /// tab's Orchestrator and its Claude Code was told so again. Once for each
    /// compact.
    void sessionCompacted(const QString &sessionId, double unixMs, bool automatic, bool reminded, double before,
                          double after);
    /// The tab `from` acted on or wrote to `to` (MSG_TAB_LINK, CAP2_TAB_LINK
    /// only): `kind` a TabLinkKind, at `unixMs`. Never what was said.
    void tabLinked(const QString &from, const QString &to, int kind, qint64 unixMs);
    /// These asks come from one request and are shown as one
    /// (MSG_TAB_HANDOVER_GROUP); it comes before the asks it names.
    void tabHandoverGrouped(quint32 groupId, const QVariantList &askIds);
    /// Every tab handed over now (MSG_TAB_HANDOVER_STATE), the whole list each
    /// time, as rows of {target, owner, ownerTitle, opened}; `opened`: its owner
    /// opened it itself, false from a daemon that did not grant CAP2_ORCHESTRATOR.
    void tabHandoverState(const QVariantList &handovers);
    // Daemon -> Mac: please build + send a content fingerprint for this claude
    // session so the daemon can match its local .jsonl transcript. Routed to the
    // owning KSession (which compares its daemonSessionId).
    void transcriptFingerprintRequested(const QString &sessionId);
    // Daemon -> client: a per-session auto-answer policy change (another client
    // toggled it, or the current value on a fresh attach). Routed to the owning
    // KSession by session id, which applies it locally WITHOUT echoing back.
    void autoAnswerPolicyReceived(const QString &sessionId, bool enabled);
    /// status is a NoteStatus. On NOTE_CONFLICT the text/revision are the
    /// daemon's CURRENT value, so a caller can merge without a second trip.
    void sessionNoteReceived(const QString &sessionId, quint8 scope, quint8 status,
                             quint32 revision, const QString &text,
                             quint32 requestId);
    /// The daemon answered NOTE_MIGRATED to a NOTE_OP_MIGRATE sent on this
    /// connection: session `toSessionId` has a copy of the note of
    /// `fromSessionId`, whose record is kept. Emitted just before that
    /// answer's sessionNoteReceived().
    void noteMigrated(const QString &fromSessionId, const QString &toSessionId);
    // Daemon -> client: the per-session ARMED phrase subset changed (a remote
    // ticked a phrase, or the stored value arrived on attach). Routed to the
    // owning KSession by session id. NOT a request to send anything back.
    void autoAnswerSessionPhrasesReceived(const QString &sessionId,
                                          quint32 listVersion,
                                          const QStringList &phraseIds);

private:
    explicit DaemonClient(QObject *parent = nullptr);
    ~DaemonClient() override;

    static QString _socketPath();

    QLocalSocket *_socket;
    QByteArray _recvBuf;
    QHash<QByteArray, PersistentPty *> _sessions;

    // A session-op is a CREATE / CREATE_WITH_SCROLLBACK / ATTACH that the
    // daemon answers with exactly one reply (CREATE_OK / ATTACH_OK / ERROR).
    // These are serialized through a single-in-flight queue (below) so only
    // one is outstanding at a time. This is required because callers
    // (PersistentPty::start() / attachToSession()) each block in a nested
    // QEventLoop that pumps the event loop, which would otherwise let the next
    // tab's op start before the prior reply arrives. With concurrent ops the
    // replies cannot be correlated safely: MSG_ERROR carries no session id, so
    // a misrouted/dropped reply makes one tab silently fall back to a LOCAL
    // pty (invisible to remote clients). Single-in-flight makes every reply
    // unambiguously belong to the active op.
    struct SessionOp {
        enum Type { Create, CreateWithScrollback, Attach };
        Type type = Create;
        QPointer<PersistentPty> pty;   // auto-nulls if the pty is destroyed
        uint8_t messageType = 0;       // MSG_CREATE / MSG_CREATE_WITH_SCROLLBACK / MSG_ATTACH
        QByteArray payload;            // prebuilt wire payload (for ATTACH this is the uuid)
    };
    QList<SessionOp> _pendingSessionOps;
    SessionOp _activeSessionOp;
    bool _sessionOpInFlight;

    // Build a session-op and enqueue it; sends immediately if nothing is in flight.
    void _enqueueSessionOp(SessionOp::Type type, uint8_t messageType,
                           PersistentPty *pty, const QByteArray &payload);
    // Send the head of the queue if the socket is free and connected (skips dead ptys).
    void _startNextSessionOp();
    // Clear the active op and advance the queue — called from each reply handler.
    void _finishSessionOp();
    // Fail the active + all queued ops so their wait-loops unblock, then clear (disconnect path).
    void _failPendingSessionOps(uint8_t code, const QString &msg);

    QTimer *_heartbeatTimer;
    QTimer *_reconnectTimer;
    int _reconnectAttempts;
    static constexpr int kMaxReconnectAttempts = 30;   // 30 x 2s = 60s
    static constexpr int kReconnectIntervalMs = 2000;
    uint32_t _capabilities;
    uint32_t _capabilities2;
    uint32_t _capabilities3;
    bool _authenticated;
    bool _reconnecting;  // true while auto-reconnect retry loop is active
    bool _refusedForVersion = false;  // see refusedForVersion()

    // Handing tabs over, as this connection's daemon last told it: the asks
    // that have not ended, and the tabs handed over. Only these may be
    // answered or taken back, and both are forgotten with the connection.
    QSet<quint32> _handoverAsks;
    QSet<QByteArray> _handedOverTabs;
    // The app's own asks this connection's daemon was told of (sendPaneAsk())
    // and that are not over: only these can be answered or ended there.
    QSet<quint32> _paneAsks;
    void _forgetTabHandovers();

    // The MSG_TAB_ACTION_REQs that came on this connection and have no answer
    // yet, kept as _browserRequests keeps browser actions.
    QHash<quint32, QDeadlineTimer> _tabActionRequests;
    void _rememberTabActionRequest(quint32 requestId, quint32 timeoutMs);
    // What this connection last sent of what remote clients are shown: each
    // pane's MSG_PANE_AI_SESSION and MSG_PANE_AI_ASK by its session id, the
    // MSG_CLOSED_TABS and MSG_BROWSER_PANES lists, the MSG_BROWSING_DATA and
    // the MSG_WEB_SETTINGS.
    // And the remote requests that came on it and have no answer yet, each
    // kept until a newer one comes after TAB_OPEN_TIMEOUT_MS from its own, by
    // when the daemon has stopped waiting for it. All forgotten with the
    // connection.
    QHash<QByteArray, QByteArray> _aiSessionsSent;
    QHash<QByteArray, QByteArray> _aiAsksSent;
    QByteArray _closedTabsSent;
    QByteArray _browserPanesSent;
    QByteArray _browsingDataSent;
    QByteArray _webSettingsSent;
    QHash<quint32, QDeadlineTimer> _remoteActions;
    // The MSG_BROWSER_REQs that came on this connection and have no answer
    // yet, each kept until a newer one comes after the daemon has stopped
    // waiting for it; forgotten with the connection.
    QHash<quint32, QDeadlineTimer> _browserRequests;
    void _forgetAppState();
    bool _publishOnce(QHash<QByteArray, QByteArray> &sent, uint32_t cap2, uint8_t type,
                      const QByteArray &payload);
    void _rememberRemoteAction(quint32 requestId);
    void _rememberBrowserRequest(quint32 requestId, quint32 timeoutMs);

    // See setHeldNoteSources(): the sources, and the MSG_SESSION_NOTE payloads
    // held for them, with each one's source.
    QSet<QString> _heldNoteSources;
    QList<QPair<QString, QByteArray>> _heldNotes;
    // The source of each NOTE_OP_MIGRATE sent, or held, on this connection and
    // not answered yet, by its session id and request id (noteMigrated).
    QHash<QPair<QString, quint32>, QString> _migrationsSent;

    void _onReadyRead();
    void _onDisconnected();
    void _attemptReconnect();
    void _startReconnectLoop();
    void _dispatchMessage(uint8_t type, const uint8_t *payload, uint32_t len);
    void _sendRawMessage(uint8_t type, const uint8_t *payload, uint32_t len);
    void _sendSessionBlob(const QByteArray &uuid, const QByteArray &data, uint8_t msgType);
    PersistentPty *_findSession(const uint8_t *payload, uint32_t len,
                                QByteArray *uuidOut = nullptr);
};

} // namespace Konsole

Q_DECLARE_METATYPE(Konsole::DaemonSessionInfo)

#endif // DAEMONCLIENT_H
