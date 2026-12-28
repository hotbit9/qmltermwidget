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

#include "DaemonClient.h"
#include "PersistentPty.h"

#include <QCoreApplication>
#include <QDir>
#include <QStandardPaths>
#include <QDateTime>
#include <QDebug>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSet>
#include <QStringDecoder>
#include <QVariantMap>

#include <algorithm>  // std::stable_sort
#include <unistd.h>   // getuid()
#include <utility>    // std::exchange

namespace Konsole {

// What the app offers in TLV_CAPS2. Not the tab-target capability: that one is
// a helper's.
static constexpr uint32_t kAppCapabilities2 = CAP2_TAB_ACTION |
    CAP2_PANES | CAP2_CONTROL_ORIGIN | CAP2_APP_TAB_CHECK | CAP2_PANE_ARRANGE | CAP2_PANE_SIZE | CAP2_PROFILES |
    CAP2_PANE_AI_RESUME | CAP2_PANE_AI_ASK | CAP2_CLOSED_TABS | CAP2_CLOSED_TAB_DELETE | CAP2_QUIET_NOTICE |
    CAP2_BROWSER | CAP2_REMOTE_BROWSER | CAP2_REMOTE_BROWSING | CAP2_APP_NOTICE | CAP2_PROMPT_SOURCE |
    CAP2_TAB_LINK | CAP2_CLEAR_HISTORY | CAP2_CHAT_FEED | CAP2_ORCHESTRATOR;
// And in TLV_CAPS3.
static constexpr uint32_t kAppCapabilities3 = CAP3_PANE_ASKS;

// The capability word in the item `tag` of a HELLO_OK payload:
//   [1B version][4B caps][4B pid][2B mlen][model][2B vlen][version][TLV items]
// 0 when the item is missing, as from a daemon that predates it.
static uint32_t helloOkWord(const uint8_t *payload, uint32_t len, uint8_t tag)
{
    if (len < 11) return 0;
    const uint32_t versionAt = 11u + read_u16_le(payload + 9);
    if (versionAt + 2 > len) return 0;
    const uint32_t tlvAt = versionAt + 2u + read_u16_le(payload + versionAt);
    if (tlvAt > len) return 0;
    const uint8_t *value = nullptr;
    size_t valueLen = 0;
    if (!find_tlv(payload + tlvAt, len - tlvAt, tag, &value, &valueLen) || valueLen != 4)
        return 0;
    return read_u32_le(value);
}

// The TLV_CAPS2 word of a HELLO_OK payload, masked to what this client
// offered. CAP2_APP_TAB_CHECK only along with CAP2_PANES and
// CAP2_CONTROL_ORIGIN, the only way the daemon grants it: its layouts have the
// origin byte last. CAP2_ORCHESTRATOR only along with CAP2_APP_TAB_CHECK, whose
// tab id its requester follows. CAP2_PANE_ARRANGE only along with CAP2_PANES and
// CAP2_APP_TAB_CHECK, CAP2_PANE_SIZE and CAP2_PROFILES only along with
// CAP2_PANE_ARRANGE, and CAP2_CLOSED_TAB_DELETE only along with
// CAP2_CLOSED_TABS, the only ways the daemon grants them.
static uint32_t helloOkCapabilities2(const uint8_t *payload, uint32_t len)
{
    uint32_t granted = helloOkWord(payload, len, TLV_CAPS2) & kAppCapabilities2;
    if ((granted & (CAP2_PANES | CAP2_CONTROL_ORIGIN)) != (CAP2_PANES | CAP2_CONTROL_ORIGIN))
        granted &= ~CAP2_APP_TAB_CHECK;
    if (!(granted & CAP2_APP_TAB_CHECK))
        granted &= ~CAP2_ORCHESTRATOR;
    if ((granted & (CAP2_PANES | CAP2_APP_TAB_CHECK)) != (CAP2_PANES | CAP2_APP_TAB_CHECK))
        granted &= ~CAP2_PANE_ARRANGE;
    if (!(granted & CAP2_PANE_ARRANGE))
        granted &= ~(CAP2_PANE_SIZE | CAP2_PROFILES);
    if (!(granted & CAP2_CLOSED_TABS))
        granted &= ~CAP2_CLOSED_TAB_DELETE;
    return granted;
}

// The 36-byte tab id a daemon that checks the tab (CAP2_APP_TAB_CHECK) puts in a
// close, a split or a rearrangement: empty for the NULs that mean nothing to
// check, else the bytes as they came. One that is no tab's id then matches no
// tab, and the request is refused rather than carried out unchecked. Also reads
// a rearrangement's other pane and who asked (CAP2_ORCHESTRATOR), NULs for none.
static QString checkedTabAt(const uint8_t *at)
{
    static const uint8_t nuls[SESSION_ID_LEN] = {};
    if (memcmp(at, nuls, SESSION_ID_LEN) == 0) return QString();
    return QString::fromLatin1(reinterpret_cast<const char *>(at), static_cast<int>(SESSION_ID_LEN));
}

// `text` as UTF-8, cut to at most `max` bytes without splitting a character.
static QByteArray utf8Prefix(const QString &text, int max)
{
    QByteArray bytes = text.toUtf8();
    if (bytes.size() <= max) return bytes;
    int cut = max;
    while (cut > 0 && (static_cast<uchar>(bytes[cut]) & 0xC0) == 0x80)
        --cut;   // bytes[cut] continues the character before it
    bytes.truncate(cut);
    return bytes;
}

// A MSG_REMOTE_BROWSING_REQ text: at most TAB_LIST_TEXT_MAX bytes of UTF-8
// without a control byte.
static bool browsingTextOk(const uint8_t *at, size_t len)
{
    if (len > TAB_LIST_TEXT_MAX) return false;
    for (size_t i = 0; i < len; ++i)
        if (at[i] < 0x20 || at[i] == 0x7f) return false;
    QStringDecoder decoder(QStringDecoder::Utf8, QStringDecoder::Flag::Stateless);
    const QString decoded = decoder(QByteArrayView(at, static_cast<qsizetype>(len)));
    Q_UNUSED(decoded);
    return !decoder.hasError();
}

static void appendU16(QByteArray &to, int v)
{
    to.append(static_cast<char>(v & 0xff));
    to.append(static_cast<char>((v >> 8) & 0xff));
}

// ---------------------------------------------------------------
// Singleton
// ---------------------------------------------------------------

DaemonClient *DaemonClient::instance()
{
    static DaemonClient *s_instance = new DaemonClient();
    return s_instance;
}

// ---------------------------------------------------------------
// Construction / destruction
// ---------------------------------------------------------------

DaemonClient::DaemonClient(QObject *parent)
    : QObject(parent)
    , _socket(nullptr)
    , _sessionOpInFlight(false)
    , _heartbeatTimer(new QTimer(this))
    , _reconnectTimer(new QTimer(this))
    , _reconnectAttempts(0)
    , _capabilities(0)
    , _capabilities2(0)
    , _capabilities3(0)
    , _authenticated(false)
    , _reconnecting(false)
{
    _heartbeatTimer->setInterval(30000);  // 30 seconds
    connect(_heartbeatTimer, &QTimer::timeout, this, &DaemonClient::sendPing);

    _reconnectTimer->setInterval(kReconnectIntervalMs);
    _reconnectTimer->setSingleShot(false);
    connect(_reconnectTimer, &QTimer::timeout, this, &DaemonClient::_attemptReconnect);
}

DaemonClient::~DaemonClient()
{
    disconnectFromDaemon();
}

// ---------------------------------------------------------------
// Socket path (the same path the daemon listens on)
// ---------------------------------------------------------------

QString DaemonClient::_socketPath()
{
    return QStringLiteral("/tmp/crt-plus-%1/sessiond.sock")
        .arg(static_cast<unsigned>(getuid()));
}

// ---------------------------------------------------------------
// Connection management
// ---------------------------------------------------------------

bool DaemonClient::connectToDaemon()
{
    if (_socket && _socket->state() == QLocalSocket::ConnectedState)
        return true;

    // Clean up any previous socket
    if (_socket) {
        _socket->disconnect(this);
        _socket->deleteLater();
    }

    _socket = new QLocalSocket(this);
    _recvBuf.clear();
    _authenticated = false;
    _refusedForVersion = false;
    _capabilities = 0;
    _capabilities2 = 0;
    _capabilities3 = 0;
    _forgetTabHandovers();
    _forgetAppState();
    _heldNotes.clear();   // their panes send their own again on the next connection
    _migrationsSent.clear();

    connect(_socket, &QLocalSocket::readyRead, this, &DaemonClient::_onReadyRead);
    connect(_socket, &QLocalSocket::disconnected, this, &DaemonClient::_onDisconnected);

    QString path = _socketPath();
    _socket->connectToServer(path);

    if (!_socket->waitForConnected(3000)) {
        QString err = QStringLiteral("Failed to connect to daemon at %1: %2")
            .arg(path, _socket->errorString());
        qWarning() << "DaemonClient:" << err;
        emit connectionError(err);
        return false;
    }

    // Another account can make the socket's folder in /tmp before our daemon
    // does, and listen there: it is sent nothing, and nothing it sent is read.
    uid_t uid;
    gid_t gid;
    if (getpeereid(static_cast<int>(_socket->socketDescriptor()), &uid, &gid) != 0 || uid != getuid()) {
        _socket->disconnect(this);
        _socket->abort();
        QString err = QStringLiteral("Refused the daemon at %1: another account of this Mac runs it").arg(path);
        qWarning() << "DaemonClient:" << err;
        emit connectionError(err);
        return false;
    }

    // --- HELLO handshake (synchronous) ---
    // Block the readyRead signal during handshake so _onReadyRead doesn't
    // consume the HELLO_OK response before we can read it here.
    _socket->blockSignals(true);

    // HELLO payload: [1B version][4B capabilities][4B client_pid]
    //               [2B 2][2B LOCAL_PROTOCOL_VERSION]
    //               [TLV_CAPS2 item: 1B tag][1B len = 4][4B caps2]
    //               [TLV_CAPS3 item: 1B tag][1B len = 4][4B caps3]
    // A daemon of another LOCAL_PROTOCOL_VERSION refuses us with MSG_ERROR; one
    // whose executable has been replaced exits instead of answering, and the
    // reconnect loop reaches the new one.
    const uint16_t versionLen = sizeof(LOCAL_PROTOCOL_VERSION);
    QByteArray hello(11 + versionLen + 2 * 6, Qt::Uninitialized);
    uint8_t *helloData = reinterpret_cast<uint8_t *>(hello.data());
    helloData[0] = PROTOCOL_VERSION;
    write_u32_le(helloData + 1, DAEMON_CAPABILITIES);
    write_u32_le(helloData + 5, static_cast<uint32_t>(QCoreApplication::applicationPid()));
    write_u16_le(helloData + 9, versionLen);
    write_u16_le(helloData + 11, LOCAL_PROTOCOL_VERSION);
    // Offered to every daemon: an older one ignores what follows the version,
    // or the item it does not know.
    helloData[11 + versionLen] = TLV_CAPS2;
    helloData[12 + versionLen] = 4;
    write_u32_le(helloData + 13 + versionLen, kAppCapabilities2);
    helloData[17 + versionLen] = TLV_CAPS3;
    helloData[18 + versionLen] = 4;
    write_u32_le(helloData + 19 + versionLen, kAppCapabilities3);

    _sendRawMessage(MSG_HELLO, helloData, static_cast<uint32_t>(hello.size()));
    _socket->flush();  // Flush synchronously during handshake only

    // Wait for HELLO_OK
    if (!_socket->waitForReadyRead(3000)) {
        QString err = QStringLiteral("Daemon did not respond to HELLO");
        qWarning() << "DaemonClient:" << err;
        emit connectionError(err);
        _socket->blockSignals(false);
        _socket->disconnectFromServer();
        if (_socket->state() == QLocalSocket::UnconnectedState ||
                _socket->error() == QLocalSocket::PeerClosedError) {
            _startReconnectLoop();
        }
        return false;
    }

    // Read the response
    _recvBuf.append(_socket->readAll());

    // Need at least HEADER_SIZE bytes to parse
    if (static_cast<size_t>(_recvBuf.size()) < HEADER_SIZE) {
        QString err = QStringLiteral("Incomplete HELLO_OK response");
        qWarning() << "DaemonClient:" << err;
        emit connectionError(err);
        _socket->blockSignals(false);
        _socket->disconnectFromServer();
        return false;
    }

    const uint8_t *buf = reinterpret_cast<const uint8_t *>(_recvBuf.constData());
    uint8_t type = buf[0];
    uint32_t payloadLen = read_u32_le(buf + 1);

    if (type == MSG_ERROR) {
        // The HELLO above is well formed, so the daemon answers it with
        // ERR_PROTOCOL_ERROR only when its version is not ours: its
        // LOCAL_PROTOCOL_VERSION differs, or its PROTOCOL_VERSION is newer.
        _refusedForVersion = payloadLen >= 1
            && static_cast<size_t>(_recvBuf.size()) >= HEADER_SIZE + 1
            && buf[HEADER_SIZE] == ERR_PROTOCOL_ERROR;
        QString err = QStringLiteral("Daemon rejected HELLO");
        if (payloadLen >= 3 && static_cast<size_t>(_recvBuf.size()) >= HEADER_SIZE + payloadLen) {
            const uint8_t *p = buf + HEADER_SIZE;
            // Error payload: [1B code][2B msg_len][msg...]
            uint16_t msgLen = read_u16_le(p + 1);
            if (3 + msgLen <= payloadLen)
                err = QStringLiteral("Daemon rejected HELLO: %1")
                    .arg(QString::fromUtf8(reinterpret_cast<const char *>(p + 3), msgLen));
        }
        qWarning() << "DaemonClient:" << err;
        emit connectionError(err);
        _recvBuf.clear();
        _socket->blockSignals(false);
        _socket->disconnectFromServer();
        return false;
    }

    if (type != MSG_HELLO_OK || static_cast<size_t>(_recvBuf.size()) < HEADER_SIZE + payloadLen) {
        QString err = QStringLiteral("Unexpected response to HELLO (type=0x%1)")
            .arg(type, 2, 16, QLatin1Char('0'));
        qWarning() << "DaemonClient:" << err;
        emit connectionError(err);
        _recvBuf.clear();
        _socket->blockSignals(false);
        _socket->disconnectFromServer();
        return false;
    }

    // Parse HELLO_OK: [1B version][4B capabilities][4B daemon_pid][2B model_len][model...]
    // [2B 2][2B LOCAL_PROTOCOL_VERSION], which the daemon checked against ours.
    const uint8_t *payload = buf + HEADER_SIZE;
    if (payloadLen >= 9) {
        // uint8_t daemonVersion = payload[0];
        _capabilities = read_u32_le(payload + 1);
        // uint32_t daemonPid = read_u32_le(payload + 5);
    }
    _capabilities2 = helloOkCapabilities2(payload, payloadLen);
    _capabilities3 = helloOkWord(payload, payloadLen, TLV_CAPS3) & kAppCapabilities3;
    _authenticated = true;

    // Consume the HELLO_OK message from the receive buffer
    _recvBuf.remove(0, static_cast<int>(HEADER_SIZE + payloadLen));

    // Unblock signals now that handshake is complete
    _socket->blockSignals(false);

    // Start heartbeat timer
    _heartbeatTimer->start();

    qDebug() << "DaemonClient: connected to daemon, capabilities=" << Qt::hex << _capabilities;
    emit connected();

    // Flush any session-op enqueued while the socket was briefly down. The
    // queue only advances on a daemon reply, so a connect is the other place
    // it needs a kick to send the head op now that the socket is up.
    _startNextSessionOp();

    // What the daemon sent right behind HELLO_OK -- the list of handed-over
    // tabs, which it sends as soon as the app connects -- can have come in the
    // same read, and readyRead does not fire again for bytes already read.
    if (!_recvBuf.isEmpty())
        QMetaObject::invokeMethod(this, [this]() { _onReadyRead(); }, Qt::QueuedConnection);
    return true;
}

void DaemonClient::disconnectFromDaemon()
{
    _heartbeatTimer->stop();
    _reconnectTimer->stop();
    _reconnecting = false;
    _reconnectAttempts = 0;
    _authenticated = false;
    _capabilities = 0;
    _capabilities2 = 0;
    _capabilities3 = 0;
    _forgetTabHandovers();
    _forgetAppState();
    _heldNotes.clear();   // their panes send their own again on the next connection
    _migrationsSent.clear();
    _failPendingSessionOps(ERR_INTERNAL_ERROR,
                           QStringLiteral("daemon connection closed"));
    _recvBuf.clear();

    if (_socket) {
        _socket->disconnect(this);
        if (_socket->state() == QLocalSocket::ConnectedState)
            _socket->disconnectFromServer();
        _socket->deleteLater();
        _socket = nullptr;
    }
}

bool DaemonClient::isConnected() const
{
    return _socket &&
           _socket->state() == QLocalSocket::ConnectedState &&
           _authenticated;
}

uint32_t DaemonClient::negotiatedCapabilities() const
{
    return _capabilities;
}

uint32_t DaemonClient::negotiatedCapabilities2() const
{
    return _capabilities2;
}

bool DaemonClient::isLowercaseUuid(const QString &id)
{
    if (id.size() != static_cast<int>(SESSION_ID_LEN)) return false;
    for (int i = 0; i < id.size(); ++i) {
        const char16_t c = id.at(i).unicode();
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != u'-') return false;
        } else if (!((c >= u'0' && c <= u'9') || (c >= u'a' && c <= u'f'))) {
            return false;
        }
    }
    return true;
}

// ---------------------------------------------------------------
// Session registration
// ---------------------------------------------------------------

void DaemonClient::registerSession(const QByteArray &uuid, PersistentPty *pty)
{
    _sessions.insert(uuid, pty);
}

void DaemonClient::unregisterSession(const QByteArray &uuid)
{
    _sessions.remove(uuid);
    // What was sent for its pane goes with it, so these hold only the panes
    // there are; should the session come back, its next publish goes out.
    _aiSessionsSent.remove(uuid);
    _aiAsksSent.remove(uuid);
}

// ---------------------------------------------------------------
// Raw message sending
// ---------------------------------------------------------------

void DaemonClient::_sendRawMessage(uint8_t type, const uint8_t *payload, uint32_t len)
{
    if (!_socket || _socket->state() != QLocalSocket::ConnectedState) {
        qWarning() << "DaemonClient: cannot send, not connected";
        return;
    }

    if (len > MAX_MESSAGE_SIZE) {
        qWarning() << "DaemonClient: message type" << Qt::hex << type
                   << "payload too large:" << Qt::dec << len
                   << "bytes (max" << MAX_MESSAGE_SIZE << "), dropping";
        return;
    }

    QByteArray msg;
    msg.resize(static_cast<int>(HEADER_SIZE + len));
    uint8_t *dst = reinterpret_cast<uint8_t *>(msg.data());
    write_header(dst, type, len);
    if (len > 0 && payload)
        memcpy(dst + HEADER_SIZE, payload, len);

    _socket->write(msg);
}

// ---------------------------------------------------------------
// Protocol message senders
// ---------------------------------------------------------------

void DaemonClient::sendCreate(PersistentPty *pty, const QString &shell,
                               const QStringList &args, const QStringList &env,
                               const QString &cwd, uint16_t rows, uint16_t cols,
                               qint64 createdAt)
{
    if (!isConnected()) return;

    QByteArray shellUtf8 = shell.toUtf8();
    QByteArray cwdUtf8 = cwd.toUtf8();

    // Optional trailing [8B created_at] (restore path only; preserves original
    // session age). Omitted when 0 so the daemon stamps the current time.
    const bool sendCreatedAt = createdAt > 0;

    // Calculate payload size:
    // [2B len][shell] + [2B count] + sum([2B len][arg]) + [2B count] + sum([2B len][env]) +
    // [2B len][cwd] + [2B rows][2B cols] + [optional 8B created_at]
    uint32_t payloadSize = 0;
    payloadSize += 2 + static_cast<uint32_t>(shellUtf8.size());
    payloadSize += 2;  // args count
    QList<QByteArray> argsUtf8;
    for (const QString &a : args) {
        QByteArray u = a.toUtf8();
        payloadSize += 2 + static_cast<uint32_t>(u.size());
        argsUtf8.append(u);
    }
    payloadSize += 2;  // env count
    QList<QByteArray> envUtf8;
    for (const QString &e : env) {
        QByteArray u = e.toUtf8();
        payloadSize += 2 + static_cast<uint32_t>(u.size());
        envUtf8.append(u);
    }
    payloadSize += 2 + static_cast<uint32_t>(cwdUtf8.size());
    payloadSize += 4;  // rows + cols
    if (sendCreatedAt)
        payloadSize += 8;  // created_at

    QByteArray payload;
    payload.resize(static_cast<int>(payloadSize));
    uint8_t *p = reinterpret_cast<uint8_t *>(payload.data());
    size_t pos = 0;

    // Shell
    pos += write_string(p + pos, shellUtf8.constData(),
                         static_cast<size_t>(shellUtf8.size()));

    // Args
    write_u16_le(p + pos, static_cast<uint16_t>(argsUtf8.size()));
    pos += 2;
    for (const QByteArray &a : argsUtf8) {
        pos += write_string(p + pos, a.constData(), static_cast<size_t>(a.size()));
    }

    // Env
    write_u16_le(p + pos, static_cast<uint16_t>(envUtf8.size()));
    pos += 2;
    for (const QByteArray &e : envUtf8) {
        pos += write_string(p + pos, e.constData(), static_cast<size_t>(e.size()));
    }

    // Cwd
    pos += write_string(p + pos, cwdUtf8.constData(),
                         static_cast<size_t>(cwdUtf8.size()));

    // Rows + cols
    write_u16_le(p + pos, rows); pos += 2;
    write_u16_le(p + pos, cols); pos += 2;

    // Optional created_at (must be the very last 8 bytes; daemon probes for an
    // exact 8-byte trailer to stay backward compatible with old payloads).
    if (sendCreatedAt) {
        write_u64_le(p + pos, static_cast<uint64_t>(createdAt)); pos += 8;
    }

    _enqueueSessionOp(SessionOp::Create, MSG_CREATE, pty, payload);
}

void DaemonClient::sendCreateWithScrollback(PersistentPty *pty, const QString &shell,
                                             const QStringList &args, const QStringList &env,
                                             const QString &cwd,
                                             uint16_t rows, uint16_t cols,
                                             const QByteArray &scrollback,
                                             qint64 createdAt)
{
    if (!isConnected()) return;

    QByteArray shellUtf8 = shell.toUtf8();
    QByteArray cwdUtf8 = cwd.toUtf8();

    // Optional trailing [8B created_at], placed AFTER the scrollback block so
    // the daemon's exact 8-byte trailer probe is unambiguous despite the
    // variable-length scrollback. Omitted when 0 (the daemon then stamps now).
    const bool sendCreatedAt = createdAt > 0;

    // Base CREATE layout + [4B scrollback_len][scrollback_bytes] + [optional 8B created_at]
    uint32_t payloadSize = 0;
    payloadSize += 2 + static_cast<uint32_t>(shellUtf8.size());
    payloadSize += 2;  // args count
    QList<QByteArray> argsUtf8;
    for (const QString &a : args) {
        QByteArray u = a.toUtf8();
        payloadSize += 2 + static_cast<uint32_t>(u.size());
        argsUtf8.append(u);
    }
    payloadSize += 2;  // env count
    QList<QByteArray> envUtf8;
    for (const QString &e : env) {
        QByteArray u = e.toUtf8();
        payloadSize += 2 + static_cast<uint32_t>(u.size());
        envUtf8.append(u);
    }
    payloadSize += 2 + static_cast<uint32_t>(cwdUtf8.size());
    payloadSize += 4;  // rows + cols
    payloadSize += 4;  // scrollback length
    payloadSize += static_cast<uint32_t>(scrollback.size());
    if (sendCreatedAt)
        payloadSize += 8;  // created_at (trailing)

    QByteArray payload;
    payload.resize(static_cast<int>(payloadSize));
    uint8_t *p = reinterpret_cast<uint8_t *>(payload.data());
    size_t pos = 0;

    // Shell
    pos += write_string(p + pos, shellUtf8.constData(),
                         static_cast<size_t>(shellUtf8.size()));

    // Args
    write_u16_le(p + pos, static_cast<uint16_t>(argsUtf8.size()));
    pos += 2;
    for (const QByteArray &a : argsUtf8) {
        pos += write_string(p + pos, a.constData(), static_cast<size_t>(a.size()));
    }

    // Env
    write_u16_le(p + pos, static_cast<uint16_t>(envUtf8.size()));
    pos += 2;
    for (const QByteArray &e : envUtf8) {
        pos += write_string(p + pos, e.constData(), static_cast<size_t>(e.size()));
    }

    // Cwd
    pos += write_string(p + pos, cwdUtf8.constData(),
                         static_cast<size_t>(cwdUtf8.size()));

    // Rows + cols
    write_u16_le(p + pos, rows); pos += 2;
    write_u16_le(p + pos, cols); pos += 2;

    // Scrollback length + bytes
    write_u32_le(p + pos, static_cast<uint32_t>(scrollback.size()));
    pos += 4;
    if (!scrollback.isEmpty()) {
        memcpy(p + pos, scrollback.constData(),
               static_cast<size_t>(scrollback.size()));
        pos += static_cast<size_t>(scrollback.size());
    }

    // Optional created_at — must be the very last 8 bytes (after scrollback).
    if (sendCreatedAt) {
        write_u64_le(p + pos, static_cast<uint64_t>(createdAt)); pos += 8;
    }

    _enqueueSessionOp(SessionOp::CreateWithScrollback, MSG_CREATE_WITH_SCROLLBACK, pty, payload);
}

void DaemonClient::sendAttach(const QByteArray &uuid)
{
    if (uuid.size() != static_cast<int>(SESSION_ID_LEN)) return;

    // ATTACH payload is just the 36-byte uuid; route the reply to the pty that owns it (if any).
    _enqueueSessionOp(SessionOp::Attach, MSG_ATTACH, _sessions.value(uuid, nullptr), uuid);
}

// ---------------------------------------------------------------
// Session-op queue (single-in-flight serialization)
//
// CREATE / CREATE_WITH_SCROLLBACK / ATTACH each get exactly one daemon reply
// (CREATE_OK / ATTACH_OK / ERROR). We keep at most one outstanding so every
// reply unambiguously belongs to _activeSessionOp — crucial because MSG_ERROR
// carries no session id. The queue advances only when a daemon reply is
// dispatched (in the MSG_CREATE_OK / MSG_ATTACH_OK / MSG_ERROR handlers, via
// _finishSessionOp()), NOT when a caller's nested QEventLoop returns. So
// op1's reply sends op2, op2's reply sends op3, and replies unwind in LIFO
// order without deadlock even though the callers' wait-loops are stacked.
// ---------------------------------------------------------------

void DaemonClient::_enqueueSessionOp(SessionOp::Type type, uint8_t messageType,
                                     PersistentPty *pty, const QByteArray &payload)
{
    SessionOp op;
    op.type = type;
    op.pty = QPointer<PersistentPty>(pty);
    op.messageType = messageType;
    op.payload = payload;
    _pendingSessionOps.append(op);
    _startNextSessionOp();
}

void DaemonClient::_startNextSessionOp()
{
    if (_sessionOpInFlight || !isConnected())
        return;

    // Pop the next op, skipping any whose pty was destroyed while queued.
    while (!_pendingSessionOps.isEmpty()) {
        SessionOp op = _pendingSessionOps.takeFirst();
        if (op.pty.isNull())
            continue;  // owner gone — nothing to route the reply to

        _activeSessionOp = op;
        _sessionOpInFlight = true;
        _sendRawMessage(op.messageType,
                        reinterpret_cast<const uint8_t *>(op.payload.constData()),
                        static_cast<uint32_t>(op.payload.size()));
        return;
    }
}

void DaemonClient::_finishSessionOp()
{
    _activeSessionOp = SessionOp();
    _sessionOpInFlight = false;
    _startNextSessionOp();
}

void DaemonClient::_failPendingSessionOps(uint8_t code, const QString &msg)
{
    // Notify the active op (if any) and every queued op of failure so their
    // PersistentPty wait-loops unblock, then clear the queue + flags.
    if (_activeSessionOp.pty)
        _activeSessionOp.pty->handleError(code, msg);
    for (const SessionOp &op : _pendingSessionOps) {
        if (op.pty)
            op.pty->handleError(code, msg);
    }
    _pendingSessionOps.clear();
    _activeSessionOp = SessionOp();
    _sessionOpInFlight = false;
}

void DaemonClient::sendDetach(const QByteArray &uuid)
{
    if (!isConnected()) return;
    if (uuid.size() != static_cast<int>(SESSION_ID_LEN)) return;
    _sendRawMessage(MSG_DETACH, reinterpret_cast<const uint8_t *>(uuid.constData()),
                    SESSION_ID_LEN);
}

void DaemonClient::sendDestroy(const QByteArray &uuid)
{
    if (!isConnected()) return;
    if (uuid.size() != static_cast<int>(SESSION_ID_LEN)) return;
    _sendRawMessage(MSG_DESTROY, reinterpret_cast<const uint8_t *>(uuid.constData()),
                    SESSION_ID_LEN);
}

void DaemonClient::sendInput(const QByteArray &uuid, const char *data, int len)
{
    if (!isConnected()) return;
    if (uuid.size() != static_cast<int>(SESSION_ID_LEN)) return;
    if (!data || len <= 0) return;

    QByteArray payload;
    payload.resize(static_cast<int>(SESSION_ID_LEN) + len);
    memcpy(payload.data(), uuid.constData(), SESSION_ID_LEN);
    memcpy(payload.data() + SESSION_ID_LEN, data, static_cast<size_t>(len));

    _sendRawMessage(MSG_INPUT, reinterpret_cast<const uint8_t *>(payload.constData()),
                    static_cast<uint32_t>(payload.size()));
}

void DaemonClient::sendResize(const QByteArray &uuid, uint16_t rows, uint16_t cols)
{
    if (!isConnected()) return;
    if (uuid.size() != static_cast<int>(SESSION_ID_LEN)) return;

    uint8_t payload[SESSION_ID_LEN + 4];
    memcpy(payload, uuid.constData(), SESSION_ID_LEN);
    write_u16_le(payload + SESSION_ID_LEN, rows);
    write_u16_le(payload + SESSION_ID_LEN + 2, cols);

    _sendRawMessage(MSG_RESIZE, payload, sizeof(payload));
}

void DaemonClient::sendSignal(const QByteArray &uuid, int signal)
{
    if (!isConnected()) return;
    if (uuid.size() != static_cast<int>(SESSION_ID_LEN)) return;

    uint8_t payload[SESSION_ID_LEN + 4];
    memcpy(payload, uuid.constData(), SESSION_ID_LEN);
    write_u32_le(payload + SESSION_ID_LEN, static_cast<uint32_t>(signal));

    _sendRawMessage(MSG_SEND_SIGNAL, payload, sizeof(payload));
}

void DaemonClient::sendPing()
{
    if (!isConnected()) return;

    // PING: [8B timestamp]
    uint8_t payload[8];
    uint64_t now = static_cast<uint64_t>(QDateTime::currentMSecsSinceEpoch());
    write_u64_le(payload, now);

    _sendRawMessage(MSG_PING, payload, sizeof(payload));
}

void DaemonClient::sendSetTermios(const QByteArray &uuid,
                                   uint32_t iflag, uint32_t oflag,
                                   uint32_t cflag, uint32_t lflag,
                                   uint8_t verase, bool flowControl, bool utf8)
{
    if (!isConnected()) return;
    if (uuid.size() != static_cast<int>(SESSION_ID_LEN)) return;

    // [36B session_id][4B iflag][4B oflag][4B cflag][4B lflag][1B verase][1B flow][1B utf8]
    uint8_t payload[SESSION_ID_LEN + 19];
    memcpy(payload, uuid.constData(), SESSION_ID_LEN);
    size_t p = SESSION_ID_LEN;
    write_u32_le(payload + p, iflag); p += 4;
    write_u32_le(payload + p, oflag); p += 4;
    write_u32_le(payload + p, cflag); p += 4;
    write_u32_le(payload + p, lflag); p += 4;
    payload[p++] = verase;
    payload[p++] = flowControl ? 1 : 0;
    payload[p++] = utf8 ? 1 : 0;

    _sendRawMessage(MSG_SET_TERMIOS, payload, sizeof(payload));
}

void DaemonClient::sendFgProcessQuery(const QByteArray &uuid)
{
    if (!isConnected()) return;
    if (uuid.size() != static_cast<int>(SESSION_ID_LEN)) return;
    _sendRawMessage(MSG_FG_PROCESS_QUERY,
                    reinterpret_cast<const uint8_t *>(uuid.constData()),
                    SESSION_ID_LEN);
}

void DaemonClient::sendList()
{
    if (!isConnected()) return;
    _sendRawMessage(MSG_LIST, nullptr, 0);
}

void DaemonClient::sendPairingCodeRequest()
{
    if (!isConnected()) return;
    _sendRawMessage(MSG_PAIRING_CODE_REQ, nullptr, 0);
}

void DaemonClient::sendRemoteStatusRequest()
{
    if (!isConnected()) return;
    _sendRawMessage(MSG_REMOTE_STATUS_REQ, nullptr, 0);
}

void DaemonClient::sendRemoteClientsRequest()
{
    if (!isConnected()) return;
    _sendRawMessage(MSG_REMOTE_CLIENTS_REQ, nullptr, 0);
}

void DaemonClient::sendDisconnectClient(int clientFd)
{
    if (!isConnected()) return;

    uint8_t payload[4];
    write_u32_le(payload, static_cast<uint32_t>(clientFd));
    _sendRawMessage(MSG_DISCONNECT_CLIENT, payload, sizeof(payload));
}

void DaemonClient::sendPairedDevicesRequest()
{
    if (!isConnected()) return;
    _sendRawMessage(MSG_PAIRED_DEVICES_REQ, nullptr, 0);
}

void DaemonClient::sendRevokeDevice(const QString &deviceId)
{
    if (!isConnected()) return;

    QByteArray idUtf8 = deviceId.toUtf8();
    QByteArray payload;
    payload.resize(2 + idUtf8.size());
    uint8_t *p = reinterpret_cast<uint8_t *>(payload.data());
    write_string(p, idUtf8.constData(), static_cast<size_t>(idUtf8.size()));

    _sendRawMessage(MSG_REVOKE_DEVICE,
                    reinterpret_cast<const uint8_t *>(payload.constData()),
                    static_cast<uint32_t>(payload.size()));
}

void DaemonClient::sendDeviceRename(const QString &deviceId, const QString &name)
{
    if (!isConnected()) return;

    // [2B+device_id][2B+name]. The daemon takes a name of at most
    // PAIRED_DEVICE_NAME_MAX bytes and drops a longer one whole.
    const QByteArray idUtf8 = deviceId.toUtf8();
    const QByteArray nameUtf8 = name.toUtf8();
    if (nameUtf8.size() > qsizetype(PAIRED_DEVICE_NAME_MAX)) return;
    QByteArray payload;
    payload.resize(2 + idUtf8.size() + 2 + nameUtf8.size());
    uint8_t *p = reinterpret_cast<uint8_t *>(payload.data());
    p += write_string(p, idUtf8.constData(), static_cast<size_t>(idUtf8.size()));
    write_string(p, nameUtf8.constData(), static_cast<size_t>(nameUtf8.size()));

    _sendRawMessage(MSG_DEVICE_RENAME,
                    reinterpret_cast<const uint8_t *>(payload.constData()),
                    static_cast<uint32_t>(payload.size()));
}

void DaemonClient::_sendSessionBlob(const QByteArray &uuid, const QByteArray &data,
                                     uint8_t msgType)
{
    if (!isConnected()) return;
    if (uuid.size() != static_cast<int>(SESSION_ID_LEN)) return;

    QByteArray payload;
    payload.resize(static_cast<int>(SESSION_ID_LEN) + data.size());
    memcpy(payload.data(), uuid.constData(), SESSION_ID_LEN);
    memcpy(payload.data() + SESSION_ID_LEN, data.constData(),
           static_cast<size_t>(data.size()));

    _sendRawMessage(msgType,
                    reinterpret_cast<const uint8_t *>(payload.constData()),
                    static_cast<uint32_t>(payload.size()));
}

void DaemonClient::sendColorScheme(const QByteArray &uuid, const QByteArray &colorData)
{
    _sendSessionBlob(uuid, colorData, MSG_COLOR_SCHEME);
}

void DaemonClient::sendFontInfo(const QByteArray &uuid, const QByteArray &fontData)
{
    _sendSessionBlob(uuid, fontData, MSG_FONT_INFO);
}

void DaemonClient::sendFontData(const QByteArray &uuid, const QByteArray &fontData)
{
    _sendSessionBlob(uuid, fontData, MSG_FONT_DATA);
}

void DaemonClient::sendFontHash(const QByteArray &uuid, const QByteArray &hashData)
{
    _sendSessionBlob(uuid, hashData, MSG_FONT_HASH);
}

void DaemonClient::sendCursorSettings(const QByteArray &uuid, const QByteArray &cursorData)
{
    _sendSessionBlob(uuid, cursorData, MSG_CURSOR_SETTINGS);
}

void DaemonClient::sendCursorVisibility(const QByteArray &uuid, const QByteArray &visData)
{
    _sendSessionBlob(uuid, visData, MSG_CURSOR_VISIBILITY);
}

void DaemonClient::sendSessionRuntimeState(const QByteArray &uuid, quint8 flags)
{
    if (!(negotiatedCapabilities() & CAP_SESSION_RUNTIME_STATE))
        return;   // unknown opcodes draw ERR_PROTOCOL_ERROR, so gate the send
    QByteArray blob;
    blob.append(static_cast<char>(flags));
    _sendSessionBlob(uuid, blob, MSG_SESSION_RUNTIME_STATE);
}

QByteArray DaemonClient::paneBlock(const QString &tabId, int index, int count, const QString &place,
                                   const QString &name, const QString &autoTitle, bool main,
                                   const QString &orchestrator)
{
    if (!isLowercaseUuid(tabId)) return QByteArray();
    if (count < 1 || count > PANE_COUNT_MAX || index < 0 || index >= count) return QByteArray();
    // A place the daemon would refuse would cost the whole block, name and tab
    // id included; sent empty, it costs only the place.
    bool placeOk = count > 1 && place.size() <= static_cast<int>(PANE_PLACE_MAX);
    for (int i = 0; placeOk && i < place.size(); ++i) {
        const char16_t c = place.at(i).unicode();
        placeOk = (c >= u'a' && c <= u'z') || c == u'-';
    }
    const QByteArray placeBytes = placeOk ? place.toLatin1() : QByteArray();
    const QByteArray nameBytes = utf8Prefix(name, static_cast<int>(PANE_NAME_MAX));
    const QByteArray autoBytes = utf8Prefix(autoTitle, static_cast<int>(PANE_NAME_MAX));

    QByteArray block = tabId.toLatin1();
    appendU16(block, index);
    appendU16(block, count);
    appendU16(block, placeBytes.size());
    block.append(placeBytes);
    appendU16(block, nameBytes.size());
    block.append(nameBytes);
    appendU16(block, autoBytes.size());
    block.append(autoBytes);
    block.append(static_cast<char>((main ? PANE_BLOCK_MAIN : 0)
                                   | (orchestrator == QLatin1String("person") ? PANE_BLOCK_ORCHESTRATOR : 0)
                                   | (orchestrator == QLatin1String("ai") ? PANE_BLOCK_ORCHESTRATOR_BY_AI : 0)));
    return block;
}

int DaemonClient::sendSessionMeta(const QByteArray &uuid, uint32_t windowId,
                                   uint16_t tabIndex, const QString &customTitle,
                                   const QString &customWindowTitle,
                                   const QString &displayTitle,
                                   uint8_t fgR, uint8_t fgG, uint8_t fgB,
                                   uint8_t bgR, uint8_t bgG, uint8_t bgB,
                                   const QByteArray &windowUuid, const QByteArray &windowFounder,
                                   const QByteArray &paneBlock, const QByteArray &frameRgb)
{
    if (!isConnected()) return 0;
    if (uuid.size() != static_cast<int>(SESSION_ID_LEN)) return 0;

    QByteArray titleUtf8 = customTitle.toUtf8();
    if (titleUtf8.size() > 255)
        titleUtf8.truncate(255);

    QByteArray winTitleUtf8 = customWindowTitle.toUtf8();
    if (winTitleUtf8.size() > 255)
        winTitleUtf8.truncate(255);

    QByteArray displayTitleUtf8 = displayTitle.toUtf8();
    if (displayTitleUtf8.size() > 255)
        displayTitleUtf8.truncate(255);

    // A window uuid is either the full 36 bytes or the trailer is OMITTED.
    // Sending a zero-length trailer instead would mean "this session is in no
    // window", which detaches it from its note -- the opposite of what a
    // serialisation slip should do.
    const QByteArray windowUuidBytes =
        (windowUuid.size() == static_cast<int>(SESSION_ID_LEN)) ? windowUuid : QByteArray();
    const bool sendWindowUuid = !windowUuidBytes.isEmpty();
    const QByteArray founder = windowFounder.size() == static_cast<int>(SESSION_ID_LEN)
                                  ? windowFounder : QByteArray();
    // The block follows the founder trailer, so it needs both trailers before
    // it; and a daemon without CAP2_PANES takes the founder only as the last
    // field.
    const bool sendBlock = sendWindowUuid && (_capabilities2 & CAP2_PANES)
                           && !paneBlock.isEmpty() && paneBlock.size() <= 0xFFFF;
    // The frame color needs the block before it: without one, a daemon would
    // read its bytes as the window trailer.
    const bool sendFrame = sendBlock && frameRgb.size() == 3;

    // [36B session_id][4B window_id][2B tab_index]
    // [2B title_len][title][2B win_title_len][win_title][2B display_title_len][display_title]
    // [3B fg_rgb][3B bg_rgb][2B window_uuid_len][window_uuid][2B founder_len][founder]
    // [2B block_len][pane block][3B frame_rgb]
    uint32_t payloadSize = static_cast<uint32_t>(
        SESSION_ID_LEN + 4 + 2 + 2 + titleUtf8.size() + 2 + winTitleUtf8.size()
        + 2 + displayTitleUtf8.size() + 6
        + (sendWindowUuid ? 2 + windowUuidBytes.size() + 2 + founder.size() : 0)
        + (sendBlock ? 2 + paneBlock.size() : 0)
        + (sendFrame ? 3 : 0));
    QByteArray payload;
    payload.resize(static_cast<int>(payloadSize));
    uint8_t *p = reinterpret_cast<uint8_t *>(payload.data());

    memcpy(p, uuid.constData(), SESSION_ID_LEN); p += SESSION_ID_LEN;
    write_u32_le(p, windowId); p += 4;
    write_u16_le(p, tabIndex); p += 2;
    write_u16_le(p, static_cast<uint16_t>(titleUtf8.size())); p += 2;
    if (!titleUtf8.isEmpty()) {
        memcpy(p, titleUtf8.constData(), static_cast<size_t>(titleUtf8.size()));
        p += titleUtf8.size();
    }
    write_u16_le(p, static_cast<uint16_t>(winTitleUtf8.size())); p += 2;
    if (!winTitleUtf8.isEmpty()) {
        memcpy(p, winTitleUtf8.constData(), static_cast<size_t>(winTitleUtf8.size()));
        p += winTitleUtf8.size();
    }
    write_u16_le(p, static_cast<uint16_t>(displayTitleUtf8.size())); p += 2;
    if (!displayTitleUtf8.isEmpty()) {
        memcpy(p, displayTitleUtf8.constData(), static_cast<size_t>(displayTitleUtf8.size()));
        p += displayTitleUtf8.size();
    }
    *p++ = fgR; *p++ = fgG; *p++ = fgB;
    *p++ = bgR; *p++ = bgG; *p++ = bgB;
    if (sendWindowUuid) {
        write_u16_le(p, static_cast<uint16_t>(windowUuidBytes.size())); p += 2;
        memcpy(p, windowUuidBytes.constData(), static_cast<size_t>(windowUuidBytes.size()));
        p += windowUuidBytes.size();
        write_u16_le(p, static_cast<uint16_t>(founder.size())); p += 2;
        if (!founder.isEmpty()) memcpy(p, founder.constData(), static_cast<size_t>(founder.size()));
        p += founder.size();
    }
    if (sendBlock) {
        write_u16_le(p, static_cast<uint16_t>(paneBlock.size())); p += 2;
        memcpy(p, paneBlock.constData(), static_cast<size_t>(paneBlock.size()));
        p += paneBlock.size();
    }
    if (sendFrame)
        memcpy(p, frameRgb.constData(), 3);

    _sendRawMessage(MSG_SESSION_META,
                    reinterpret_cast<const uint8_t *>(payload.constData()),
                    payloadSize);
    return sendBlock ? 2 : 1;
}

void DaemonClient::sendProfileList(const QByteArray &data)
{
    if (!isConnected()) return;
    _sendRawMessage(MSG_PROFILE_LIST,
                    reinterpret_cast<const uint8_t *>(data.constData()),
                    static_cast<uint32_t>(data.size()));
}

void DaemonClient::sendProfileIndex(const QByteArray &uuid, uint16_t index)
{
    if (!isConnected()) return;
    if (uuid.size() != static_cast<int>(SESSION_ID_LEN)) return;

    // [36B session_id][2B profile_index]
    QByteArray payload;
    payload.resize(SESSION_ID_LEN + 2);
    uint8_t *p = reinterpret_cast<uint8_t *>(payload.data());
    memcpy(p, uuid.constData(), SESSION_ID_LEN);
    write_u16_le(p + SESSION_ID_LEN, index);

    _sendRawMessage(MSG_PROFILE_INDEX,
                    reinterpret_cast<const uint8_t *>(payload.constData()),
                    static_cast<uint32_t>(payload.size()));
}

bool DaemonClient::sendSessionNote(const QByteArray &uuid, quint8 op, quint8 scope,
                                  quint32 expectedRev, const QString &text,
                                  quint32 requestId)
{
    // Returns whether the bytes actually went out. A silent return would leave
    // the caller holding a draft that is never answered.
    if (!isConnected()) return false;
    if (uuid.size() != static_cast<int>(SESSION_ID_LEN)) return false;
    // Gated: an older daemon answers an unknown opcode with ERR_PROTOCOL_ERROR.
    if (!(_capabilities & CAP_SESSION_NOTE)) return false;
    // Tab notes exist only for a daemon that granted CAP2_PANES.
    if ((scope == NOTE_SCOPE_TAB || op == NOTE_OP_TAB_ADOPT) && !(_capabilities2 & CAP2_PANES))
        return false;

    const QByteArray utf8 = text.toUtf8();
    if (static_cast<size_t>(utf8.size()) > NOTE_MAX_BYTES) return false;

    QByteArray payload;
    payload.append(uuid);
    uint8_t hdr[12];
    hdr[0] = op;
    hdr[1] = scope;
    write_u32_le(hdr + 2, expectedRev);
    write_u32_le(hdr + 6, requestId);
    write_u16_le(hdr + 10, static_cast<uint16_t>(utf8.size()));
    payload.append(reinterpret_cast<const char *>(hdr), 12);
    payload.append(utf8);

    if (op == NOTE_OP_MIGRATE && scope == NOTE_SCOPE_SESSION)
        _migrationsSent.insert({QString::fromLatin1(uuid), requestId}, text);
    if (op == NOTE_OP_MIGRATE && _heldNoteSources.contains(text)) {
        _heldNotes.append({text, payload});
        return true;
    }
    _sendRawMessage(MSG_SESSION_NOTE,
                    reinterpret_cast<const uint8_t *>(payload.constData()),
                    static_cast<uint32_t>(payload.size()));
    return true;
}

void DaemonClient::setHeldNoteSources(const QSet<QString> &sources)
{
    _heldNoteSources = sources;
    const QList<QPair<QString, QByteArray>> held = std::exchange(_heldNotes, {});
    for (const auto &note : held) {
        if (_heldNoteSources.contains(note.first)) {
            _heldNotes.append(note);
        } else if (isConnected()) {
            _sendRawMessage(MSG_SESSION_NOTE, reinterpret_cast<const uint8_t *>(note.second.constData()),
                            static_cast<uint32_t>(note.second.size()));
        }
    }
}

bool DaemonClient::sendTabAdopt(const QString &tabId, const QStringList &sources, quint32 requestId)
{
    if (!isLowercaseUuid(tabId)) return false;
    QStringList ids;
    for (const QString &id : sources) {
        if (!isLowercaseUuid(id)) return false;
        if (!ids.contains(id)) ids.append(id);
    }
    if (ids.isEmpty() || ids.size() > static_cast<int>(TAB_ADOPT_MAX_SOURCES)) return false;
    // [36B tab_id][op][scope TAB][4B rev, ignored][4B request_id][2B len][N x 36B]
    return sendSessionNote(tabId.toLatin1(), NOTE_OP_TAB_ADOPT, NOTE_SCOPE_TAB, NOTE_REV_ANY,
                           ids.join(QString()), requestId);
}

void DaemonClient::sendAutoAnswerSessionPhrases(const QByteArray &uuid, quint32 listVersion,
                                                const QStringList &phraseIds)
{
    if (!isConnected()) return;
    if (uuid.size() != static_cast<int>(SESSION_ID_LEN)) return;
    // Gated: an older daemon answers an unknown opcode with ERR_PROTOCOL_ERROR.
    if (!(_capabilities & CAP_AUTO_ANSWER_SESSION_PHRASES)) return;

    // CANONICAL form -- deduped, non-empty, sorted by raw UTF-8 bytes. The
    // daemon's echo-loop guard byte-compares the body, so equivalent selections
    // must serialise identically. Sorting the byte arrays (not the QStrings)
    // because QString collation is not raw UTF-8 order for non-ASCII ids.
    QList<QByteArray> ids;
    for (const QString &id : phraseIds) {
        QByteArray u = id.toUtf8();
        if (u.isEmpty() || u.size() > 0xFFFF) continue;
        if (!ids.contains(u)) ids.append(u);
    }
    std::sort(ids.begin(), ids.end());
    if (ids.size() > static_cast<int>(MAX_AUTO_ANSWER_PHRASES))
        ids = ids.mid(0, static_cast<int>(MAX_AUTO_ANSWER_PHRASES));

    QByteArray payload;
    payload.append(uuid);
    uint8_t hdr[6];
    write_u32_le(hdr, listVersion);
    write_u16_le(hdr + 4, static_cast<uint16_t>(ids.size()));
    payload.append(reinterpret_cast<const char *>(hdr), 6);
    uint8_t lenBuf[2];
    for (const QByteArray &u : ids) {
        write_u16_le(lenBuf, static_cast<uint16_t>(u.size()));
        payload.append(reinterpret_cast<const char *>(lenBuf), 2);
        payload.append(u);
    }
    _sendRawMessage(MSG_AUTO_ANSWER_SESSION_PHRASES,
                    reinterpret_cast<const uint8_t *>(payload.constData()),
                    static_cast<uint32_t>(payload.size()));
}

void DaemonClient::sendAutoAnswerPhrases(const QByteArray &data)
{
    if (!isConnected()) return;

    // Gated deliberately, unlike sendProfileList: an older daemon answers an
    // unknown message type with ERR_PROTOCOL_ERROR rather than ignoring it, so
    // sending unconditionally is not harmless. (CAP_PROFILES exists but is never
    // checked anywhere -- do not copy that.)
    if (!(_capabilities & CAP_AUTO_ANSWER_PHRASES)) return;

    _sendRawMessage(MSG_AUTO_ANSWER_PHRASES,
                    reinterpret_cast<const uint8_t *>(data.constData()),
                    static_cast<uint32_t>(data.size()));
}

void DaemonClient::sendNotePrefs(quint8 flags)
{
    if (!isConnected()) return;
    // Gated for the same reason as sendAutoAnswerPhrases: an older daemon
    // answers an unknown message type with ERR_PROTOCOL_ERROR.
    if (!(_capabilities & CAP_NOTE_PREFS)) return;
    const uint8_t byte = flags;
    _sendRawMessage(MSG_NOTE_PREFS, &byte, 1);
}

void DaemonClient::sendTabOpenResponse(quint32 requestId, quint8 status,
                                      const QString &sessionId, const QString &tabId)
{
    if (!isConnected()) return;
    if (!(_capabilities & CAP_TAB_CONTROL)) return;
    // [4B request_id][1B status][36B session_id], the id NUL-filled unless the
    // tab is actually there to be named; with CAP2_PANES then [36B tab_id],
    // NUL-filled the same way. An older daemon drops any other size.
    uint8_t payload[4 + 1 + SESSION_ID_LEN + SESSION_ID_LEN];
    write_u32_le(payload, requestId);
    payload[4] = status;
    memset(payload + 5, 0, 2 * SESSION_ID_LEN);
    const QByteArray uuid = sessionId.toLatin1();
    if (status == TAB_OPEN_OK && uuid.size() == static_cast<int>(SESSION_ID_LEN))
        memcpy(payload + 5, uuid.constData(), SESSION_ID_LEN);
    const bool withTab = (_capabilities2 & CAP2_PANES) != 0;
    if (withTab && status == TAB_OPEN_OK && isLowercaseUuid(tabId))
        memcpy(payload + 5 + SESSION_ID_LEN, tabId.toLatin1().constData(), SESSION_ID_LEN);
    _sendRawMessage(MSG_TAB_OPEN_RESP, payload,
                    withTab ? sizeof(payload) : sizeof(payload) - SESSION_ID_LEN);
}

bool DaemonClient::sendPaneOpenResponse(quint32 requestId, quint8 status,
                                       const QString &sessionId, const QString &tabId)
{
    if (!isConnected()) return false;
    if (!(_capabilities2 & CAP2_PANES)) return false;
    // [4B request_id][1B status][36B new session][36B tab_id], both ids
    // NUL-filled unless the pane opened and both are known.
    uint8_t payload[4 + 1 + SESSION_ID_LEN + SESSION_ID_LEN];
    write_u32_le(payload, requestId);
    payload[4] = status;
    memset(payload + 5, 0, 2 * SESSION_ID_LEN);
    if (status == TAB_OPEN_OK && isLowercaseUuid(sessionId) && isLowercaseUuid(tabId)) {
        memcpy(payload + 5, sessionId.toLatin1().constData(), SESSION_ID_LEN);
        memcpy(payload + 5 + SESSION_ID_LEN, tabId.toLatin1().constData(), SESSION_ID_LEN);
    }
    _sendRawMessage(MSG_PANE_OPEN_RESP, payload, sizeof(payload));
    return true;
}

bool DaemonClient::sendPaneArrangeResponse(quint32 requestId, quint8 status)
{
    if (!isConnected()) return false;
    if (!(_capabilities2 & CAP2_PANE_ARRANGE)) return false;
    // [4B request_id][1B status]
    uint8_t payload[PANE_ARRANGE_RESP_LEN];
    write_u32_le(payload, requestId);
    payload[4] = status;
    _sendRawMessage(MSG_PANE_ARRANGE_RESP, payload, sizeof(payload));
    return true;
}

bool DaemonClient::sendProfileResponse(quint32 requestId, quint8 status, const QString &text)
{
    if (!isConnected()) return false;
    if (!(_capabilities2 & CAP2_PROFILES)) return false;
    // [4B request_id][1B status][2B len][text, at most PROFILE_TEXT_MAX bytes]
    const QByteArray bytes = utf8Prefix(text, static_cast<int>(PROFILE_TEXT_MAX));
    QByteArray payload(4 + 1 + 2, '\0');
    uint8_t *head = reinterpret_cast<uint8_t *>(payload.data());
    write_u32_le(head, requestId);
    head[4] = status;
    write_u16_le(head + 5, static_cast<uint16_t>(bytes.size()));
    payload += bytes;
    _sendRawMessage(MSG_PROFILE_RESP, reinterpret_cast<const uint8_t *>(payload.constData()),
                    static_cast<uint32_t>(payload.size()));
    return true;
}

bool DaemonClient::sendTabNotice(const QString &sessionId, const QString &text)
{
    // Only to a daemon that granted CAP2_APP_NOTICE: to any other it is an
    // unknown message, which it answers with an error.
    if (!isConnected() || !(_capabilities2 & CAP2_APP_NOTICE)) return false;
    const QByteArray id = sessionId.toLatin1();
    const QByteArray bytes = text.toUtf8();
    if (id.size() != qsizetype(SESSION_ID_LEN) || bytes.isEmpty() || bytes.size() > qsizetype(TAB_MSG_MAX))
        return false;
    for (const char c : bytes) {
        const uchar b = static_cast<uchar>(c);
        if ((b < 0x20 && b != '\n' && b != '\t') || b == 0x7f) return false;
    }
    // [36B session_id][2B len][text]
    QByteArray payload = id;
    payload.append(2, '\0');
    write_u16_le(reinterpret_cast<uint8_t *>(payload.data()) + SESSION_ID_LEN, static_cast<uint16_t>(bytes.size()));
    payload += bytes;
    _sendRawMessage(MSG_TAB_NOTICE, reinterpret_cast<const uint8_t *>(payload.constData()),
                    static_cast<uint32_t>(payload.size()));
    return true;
}

bool DaemonClient::sendBrowserResponse(quint32 requestId, quint8 status, const QVariantMap &result)
{
    // One answer per request, and only to one that came on this connection
    // and that the daemon still waits for: it takes nothing else.
    if (!isConnected() || !(_capabilities2 & CAP2_BROWSER)) return false;
    const auto pending = _browserRequests.constFind(requestId);
    if (pending == _browserRequests.cend()) return false;
    const bool late = pending->hasExpired();
    _browserRequests.erase(pending);
    if (late) return false;
    // A status this side does not know is no answer the helper can read.
    if (status > BROWSER_REFUSED) status = BROWSER_FAILED;
    QJsonObject object = QJsonObject::fromVariantMap(result);
    // An error status says why, always: the helper shows it to the AI tool.
    if (status != BROWSER_OK && !object.value(QStringLiteral("error")).isString())
        object.insert(QStringLiteral("error"), QStringLiteral("CRT Plus could not do that"));
    QByteArray json = QJsonDocument(object).toJson(QJsonDocument::Compact);
    if (json.size() > qsizetype(BROWSER_MAX_RESULT)) {
        status = BROWSER_FAILED;
        json = QByteArrayLiteral("{\"error\":\"result too large\"}");
    }
    // [4B request_id][1B status][4B result_len][result]
    QByteArray payload(4 + 1 + 4, '\0');
    uint8_t *head = reinterpret_cast<uint8_t *>(payload.data());
    write_u32_le(head, requestId);
    head[4] = status;
    write_u32_le(head + 5, static_cast<uint32_t>(json.size()));
    payload += json;
    _sendRawMessage(MSG_BROWSER_RESP, reinterpret_cast<const uint8_t *>(payload.constData()),
                    static_cast<uint32_t>(payload.size()));
    return true;
}

bool DaemonClient::sendWindowControlRefused(quint8 action, const QString &sessionId, quint8 reason)
{
    if (!isConnected()) return false;
    if (!(_capabilities2 & CAP2_CONTROL_ORIGIN) || !isLowercaseUuid(sessionId)) return false;
    // [1B action][36B session_id][1B reason]
    uint8_t payload[1 + SESSION_ID_LEN + 1];
    payload[0] = action;
    memcpy(payload + 1, sessionId.toLatin1().constData(), SESSION_ID_LEN);
    payload[1 + SESSION_ID_LEN] = reason;
    _sendRawMessage(MSG_WINDOW_CONTROL_REFUSED, payload, sizeof(payload));
    return true;
}

void DaemonClient::sendTabReadResponse(quint32 requestId, quint8 status, quint16 screenStart,
                                      quint16 cursorRow, quint16 cursorCol,
                                      const QByteArray &text)
{
    if (!isConnected()) return;
    if (!(_capabilities & CAP_TAB_READ)) return;
    // [4B request_id][1B status][2B screen_start][2B cursor_row][2B cursor_col]
    // [4B text_len][text]
    const int fixed = 4 + 1 + 2 + 2 + 2 + 4;
    QByteArray payload(fixed + text.size(), Qt::Uninitialized);
    uint8_t *p = reinterpret_cast<uint8_t *>(payload.data());
    write_u32_le(p, requestId);
    p[4] = status;
    write_u16_le(p + 5, screenStart);
    write_u16_le(p + 7, cursorRow);
    write_u16_le(p + 9, cursorCol);
    write_u32_le(p + 11, static_cast<uint32_t>(text.size()));
    if (!text.isEmpty())
        memcpy(p + fixed, text.constData(), static_cast<size_t>(text.size()));
    _sendRawMessage(MSG_TAB_READ_RESP, p, static_cast<uint32_t>(payload.size()));
}

bool DaemonClient::sendTabHandoverAnswer(quint32 askId, bool allow)
{
    // No capability bit covers these messages: an ask that came on this
    // connection is what says its daemon takes the answer. One answer per ask.
    if (!isConnected() || !_handoverAsks.remove(askId)) return false;
    // [4B ask_id][1B allow]
    uint8_t payload[4 + 1];
    write_u32_le(payload, askId);
    payload[4] = allow ? 1 : 0;
    _sendRawMessage(MSG_TAB_HANDOVER_ANSWER, payload, sizeof(payload));
    return true;
}

bool DaemonClient::sendTabHandoverRevoke(const QString &targetSessionId)
{
    const QByteArray uuid = targetSessionId.toLatin1();
    if (!isConnected() || !_handedOverTabs.contains(uuid)) return false;
    // [36B target session]
    _sendRawMessage(MSG_TAB_HANDOVER_REVOKE,
                    reinterpret_cast<const uint8_t *>(uuid.constData()), SESSION_ID_LEN);
    return true;
}

bool DaemonClient::sendPaneAsk(const QVariantMap &ask)
{
    const quint32 askId = ask.value(QStringLiteral("askId")).toUInt();
    const quint32 seconds = ask.value(QStringLiteral("secondsLeft")).toUInt();
    const int kind = ask.value(QStringLiteral("kind")).toInt();
    const QString asker = ask.value(QStringLiteral("askerSession")).toString();
    if (!isConnected() || !(_capabilities3 & CAP3_PANE_ASKS) || _paneAsks.contains(askId)) return false;
    // The daemon passes on none that breaks a rule, and would only log it.
    if (askId == 0 || seconds == 0 || seconds > TAB_HANDOVER_ASK_MS / 1000 || kind < APP_ASK_BROWSER ||
        kind > APP_ASK_DEVICE || !isLowercaseUuid(asker))
        return false;

    // [4B ask_id][4B seconds_left][36B asker session][36B NULs]
    // [2B len][asker title][2B len][asker AI][2B len][target title][2B 0][2B 0][2B len][reason]
    // [1B kind][1B flags][2B len][showing][2B len][holder AI][2B len][holder title]
    QByteArray payload(4 + 4, Qt::Uninitialized);
    write_u32_le(reinterpret_cast<uint8_t *>(payload.data()), askId);
    write_u32_le(reinterpret_cast<uint8_t *>(payload.data()) + 4, seconds);
    payload.append(asker.toLatin1());
    payload.append(static_cast<int>(SESSION_ID_LEN), '\0');
    const auto appendText = [&payload, &ask](const char *key, size_t max) {
        const QByteArray text = utf8Prefix(ask.value(QLatin1String(key)).toString(), static_cast<int>(max));
        appendU16(payload, static_cast<int>(text.size()));
        payload.append(text);
    };
    appendText("askerTitle", TAB_OPEN_MAX_TITLE);
    appendText("askerAi", TAB_HANDOVER_TEXT_MAX);
    appendText("targetTitle", TAB_OPEN_MAX_TITLE);
    appendU16(payload, 0);   // a tab's command and folder, which none of these has
    appendU16(payload, 0);
    appendText("reason", TAB_HANDOVER_REASON_MAX);
    payload.append(static_cast<char>(kind));
    payload.append(static_cast<char>(ask.value(QStringLiteral("held")).toBool() ? APP_ASK_HELD : 0));
    appendText("showing", APP_ASK_SHOWING_MAX);
    appendText("holderAi", TAB_HANDOVER_TEXT_MAX);
    appendText("holderTitle", TAB_OPEN_MAX_TITLE);
    _paneAsks.insert(askId);
    _sendRawMessage(MSG_TAB_HANDOVER_ASK, reinterpret_cast<const uint8_t *>(payload.constData()),
                    static_cast<uint32_t>(payload.size()));
    return true;
}

bool DaemonClient::sendPaneAskDone(quint32 askId, quint8 outcome)
{
    if (!isConnected() || !_paneAsks.remove(askId)) return false;
    // [4B ask_id][1B TabHandoverOutcome]
    uint8_t payload[4 + 1];
    write_u32_le(payload, askId);
    payload[4] = outcome;
    _sendRawMessage(MSG_TAB_HANDOVER_DONE, payload, sizeof(payload));
    return true;
}

void DaemonClient::_forgetTabHandovers()
{
    _handoverAsks.clear();
    _handedOverTabs.clear();
    _paneAsks.clear();
}

// A pane's record or question: the item is the pane, the session id that starts
// the payload.
bool DaemonClient::_publishOnce(QHash<QByteArray, QByteArray> &sent, uint32_t cap2, uint8_t type,
                                const QByteArray &payload)
{
    if (!isConnected() || !(_capabilities2 & cap2)) return false;
    // [36B session_id][1B flags or present]...
    if (payload.size() < static_cast<int>(SESSION_ID_LEN) + 1) return false;
    const QByteArray pane = payload.left(static_cast<int>(SESSION_ID_LEN));
    if (!isLowercaseUuid(QString::fromLatin1(pane))) return false;
    const auto last = sent.constFind(pane);
    if (last != sent.constEnd() && last.value() == payload) return false;
    sent.insert(pane, payload);
    _sendRawMessage(type, reinterpret_cast<const uint8_t *>(payload.constData()),
                    static_cast<uint32_t>(payload.size()));
    return true;
}

bool DaemonClient::sendPaneAiSession(const QByteArray &payload)
{
    return _publishOnce(_aiSessionsSent, CAP2_PANE_AI_RESUME, MSG_PANE_AI_SESSION, payload);
}

bool DaemonClient::sendPaneAiAsk(const QByteArray &payload)
{
    return _publishOnce(_aiAsksSent, CAP2_PANE_AI_ASK, MSG_PANE_AI_ASK, payload);
}

bool DaemonClient::sendClosedTabs(const QByteArray &payload)
{
    if (!isConnected() || !(_capabilities2 & CAP2_CLOSED_TABS)) return false;
    // [2B count] then the entries: the item is the whole list.
    if (payload.size() < 2 || payload == _closedTabsSent) return false;
    _closedTabsSent = payload;
    _sendRawMessage(MSG_CLOSED_TABS, reinterpret_cast<const uint8_t *>(payload.constData()),
                    static_cast<uint32_t>(payload.size()));
    return true;
}

bool DaemonClient::sendBrowserPanes(const QByteArray &payload)
{
    if (!isConnected() || !(_capabilities2 & CAP2_REMOTE_BROWSER)) return false;
    // [2B count] then the entries: the item is the whole list, as above.
    if (payload.size() < 2 || payload == _browserPanesSent) return false;
    _browserPanesSent = payload;
    _sendRawMessage(MSG_BROWSER_PANES, reinterpret_cast<const uint8_t *>(payload.constData()),
                    static_cast<uint32_t>(payload.size()));
    return true;
}

bool DaemonClient::sendBrowsingData(const QByteArray &payload)
{
    if (!isConnected() || !(_capabilities2 & CAP2_REMOTE_BROWSING)) return false;
    // [2B history_count]...[2B node_count]...: the item is the whole payload.
    if (payload.size() < 4 || payload == _browsingDataSent) return false;
    _browsingDataSent = payload;
    _sendRawMessage(MSG_BROWSING_DATA, reinterpret_cast<const uint8_t *>(payload.constData()),
                    static_cast<uint32_t>(payload.size()));
    return true;
}

bool DaemonClient::sendWebSettings(const QByteArray &payload)
{
    if (!isConnected() || !(_capabilities2 & CAP2_REMOTE_BROWSER)) return false;
    if (payload.size() < static_cast<int>(WEB_SETTINGS_MIN) || payload == _webSettingsSent) return false;
    _webSettingsSent = payload;
    _sendRawMessage(MSG_WEB_SETTINGS, reinterpret_cast<const uint8_t *>(payload.constData()),
                    static_cast<uint32_t>(payload.size()));
    return true;
}

bool DaemonClient::sendChatFeed(const QString &sessionId, quint8 kind, quint32 epoch, quint32 seq,
                                const QByteArray &json)
{
    if (!isConnected() || !(_capabilities2 & CAP2_CHAT_FEED)) return false;
    if (!isLowercaseUuid(sessionId) || kind < CHAT_FEED_STATE || kind > CHAT_FEED_GONE || json.isEmpty()
        || json.size() > qsizetype(CHAT_FEED_MAX - CHAT_FEED_FIXED)) return false;
    QByteArray payload = sessionId.toLatin1();
    payload.append(static_cast<char>(kind));
    uint8_t place[8];
    write_u32_le(place, epoch);
    write_u32_le(place + 4, seq);
    payload.append(reinterpret_cast<const char *>(place), sizeof(place));
    payload.append(json);
    _sendRawMessage(MSG_CHAT_FEED, reinterpret_cast<const uint8_t *>(payload.constData()),
                    static_cast<uint32_t>(payload.size()));
    return true;
}

bool DaemonClient::sendRemoteActionResp(quint32 requestId, quint8 status)
{
    // No bit of its own: a request that came on this connection is what says
    // its daemon takes the answer. One answer per request.
    if (!isConnected() || !_remoteActions.remove(requestId)) return false;
    // [4B request_id][1B status]
    uint8_t payload[REMOTE_ACTION_RESP_LEN];
    write_u32_le(payload, requestId);
    payload[4] = status <= REMOTE_ACTION_UNKNOWN ? status : static_cast<uint8_t>(REMOTE_ACTION_UNKNOWN);
    _sendRawMessage(MSG_REMOTE_ACTION_RESP, payload, sizeof(payload));
    return true;
}

void DaemonClient::_rememberTabActionRequest(quint32 requestId, quint32 timeoutMs)
{
    // As _rememberBrowserRequest: the daemon takes no answer after timeout_ms +
    // TAB_ACTION_TIMEOUT_MARGIN_MS.
    _tabActionRequests.removeIf([](const QHash<quint32, QDeadlineTimer>::iterator it) {
        return it.value().hasExpired();
    });
    _tabActionRequests.insert(requestId, QDeadlineTimer(qint64(timeoutMs) + TAB_ACTION_TIMEOUT_MARGIN_MS));
}

bool DaemonClient::sendTabActionResponse(quint32 requestId, quint8 status, const QVariantMap &result)
{
    // One answer per request, and only to one that came on this connection and
    // that the daemon still waits for.
    if (!isConnected() || !(_capabilities2 & CAP2_TAB_ACTION)) return false;
    const auto pending = _tabActionRequests.constFind(requestId);
    if (pending == _tabActionRequests.cend()) return false;
    const bool late = pending->hasExpired();
    _tabActionRequests.erase(pending);
    if (late) return false;
    // The daemon's own words, and a status this side does not know, are no
    // answer the helper can read.
    if (status == TAB_ACTION_NO_APP || status == TAB_ACTION_UNKNOWN || status > TAB_ACTION_REFUSED)
        status = TAB_ACTION_FAILED;
    QJsonObject object = QJsonObject::fromVariantMap(result);
    if (status != TAB_ACTION_OK && !object.value(QStringLiteral("error")).isString())
        object.insert(QStringLiteral("error"), QStringLiteral("CRT Plus could not do that"));
    QByteArray json = QJsonDocument(object).toJson(QJsonDocument::Compact);
    if (json.size() > qsizetype(TAB_ACTION_MAX_RESULT)) {
        status = TAB_ACTION_FAILED;
        json = QByteArrayLiteral("{\"error\":\"result too large\"}");
    }
    // [4B request_id][1B status][4B result_len][result]
    QByteArray payload(4 + 1 + 4, '\0');
    uint8_t *head = reinterpret_cast<uint8_t *>(payload.data());
    write_u32_le(head, requestId);
    head[4] = status;
    write_u32_le(head + 5, static_cast<uint32_t>(json.size()));
    payload += json;
    _sendRawMessage(MSG_TAB_ACTION_RESP, reinterpret_cast<const uint8_t *>(payload.constData()),
                    static_cast<uint32_t>(payload.size()));
    return true;
}

void DaemonClient::_rememberRemoteAction(quint32 requestId)
{
    // The daemon answers REMOTE_ACTION_UNKNOWN for one it has waited
    // TAB_OPEN_TIMEOUT_MS for, counted from before this side heard of it, and
    // takes no answer after that: such a one need not be kept.
    _remoteActions.removeIf([](const QHash<quint32, QDeadlineTimer>::iterator it) {
        return it.value().hasExpired();
    });
    _remoteActions.insert(requestId, QDeadlineTimer(TAB_OPEN_TIMEOUT_MS));
}

void DaemonClient::_rememberBrowserRequest(quint32 requestId, quint32 timeoutMs)
{
    // The daemon answers BROWSER_TIMEOUT for one it has waited timeout_ms +
    // BROWSER_TIMEOUT_MARGIN_MS for and takes no answer after that, as for a
    // remote action above.
    _browserRequests.removeIf([](const QHash<quint32, QDeadlineTimer>::iterator it) {
        return it.value().hasExpired();
    });
    _browserRequests.insert(requestId, QDeadlineTimer(qint64(timeoutMs) + BROWSER_TIMEOUT_MARGIN_MS));
}

void DaemonClient::_forgetAppState()
{
    _tabActionRequests.clear();
    _aiSessionsSent.clear();
    _aiAsksSent.clear();
    _closedTabsSent.clear();
    _browserPanesSent.clear();
    _browsingDataSent.clear();
    _webSettingsSent.clear();
    _remoteActions.clear();
    _browserRequests.clear();
}

void DaemonClient::sendTabRules(const QByteArray &payload)
{
    if (!isConnected()) return;
    if (!(_capabilities & CAP_TAB_RULES)) return;
    _sendRawMessage(MSG_TAB_RULES, reinterpret_cast<const uint8_t *>(payload.constData()),
                    static_cast<uint32_t>(payload.size()));
}

void DaemonClient::sendTabRuleList(const QByteArray &payload)
{
    if (!isConnected()) return;
    if (!(_capabilities & CAP_TAB_RULES)) return;
    _sendRawMessage(MSG_TAB_RULE_LIST, reinterpret_cast<const uint8_t *>(payload.constData()),
                    static_cast<uint32_t>(payload.size()));
}

void DaemonClient::sendTabPrefs(quint8 flags, quint16 quietSeconds)
{
    if (!isConnected()) return;
    if (!(_capabilities & CAP_TAB_KEYS)) return;
    // The quiet wait only to a daemon that granted CAP2_QUIET_NOTICE: an older one
    // takes the flags alone.
    uint8_t payload[3] = {flags, 0, 0};
    write_u16_le(payload + 1, quietSeconds);
    _sendRawMessage(MSG_TAB_PREFS, payload, (_capabilities2 & CAP2_QUIET_NOTICE) ? 3 : 1);
}

void DaemonClient::sendAutoAnswerPolicy(const QByteArray &uuid, bool enabled)
{
    if (!isConnected()) return;
    if (uuid.size() != static_cast<int>(SESSION_ID_LEN)) return;

    // Skip the round-trip when the daemon doesn't advertise auto-answer policy —
    // an older daemon would reject an unknown message type with ERR_PROTOCOL_ERROR.
    // (Same gating pattern as sendAuthoritativeScrollbackPush.)
    if (!(_capabilities & CAP_AUTO_ANSWER_POLICY)) return;

    // [36B session_id][1B enabled]
    QByteArray payload;
    payload.resize(SESSION_ID_LEN + 1);
    uint8_t *p = reinterpret_cast<uint8_t *>(payload.data());
    memcpy(p, uuid.constData(), SESSION_ID_LEN);
    p[SESSION_ID_LEN] = enabled ? 1 : 0;

    _sendRawMessage(MSG_AUTO_ANSWER_POLICY,
                    reinterpret_cast<const uint8_t *>(payload.constData()),
                    static_cast<uint32_t>(payload.size()));
}

void DaemonClient::sendRestoreSessionControl(const QByteArray &uuid)
{
    if (!isConnected()) return;
    if (uuid.size() != static_cast<int>(SESSION_ID_LEN)) return;
    _sendRawMessage(MSG_RESTORE_SESSION_CONTROL,
                    reinterpret_cast<const uint8_t *>(uuid.constData()),
                    SESSION_ID_LEN);
}

void DaemonClient::sendTranscriptFingerprint(const QByteArray &uuid,
                                             const QByteArray &fingerprint)
{
    if (!isConnected()) return;
    if (uuid.size() != static_cast<int>(SESSION_ID_LEN)) return;
    if (fingerprint.isEmpty()) return;

    // Clamp to the 2-byte length field (fingerprints are a few short lines, so
    // this never trips in practice).
    int fpLen = fingerprint.size();
    if (fpLen > 0xFFFF) fpLen = 0xFFFF;

    // Wire payload: [36B session_id][2B fingerprint_len LE][fingerprint UTF-8].
    QByteArray payload;
    payload.resize(static_cast<int>(SESSION_ID_LEN) + 2 + fpLen);
    uint8_t *p = reinterpret_cast<uint8_t *>(payload.data());
    memcpy(p, uuid.constData(), SESSION_ID_LEN);
    write_u16_le(p + SESSION_ID_LEN, static_cast<uint16_t>(fpLen));
    memcpy(p + SESSION_ID_LEN + 2, fingerprint.constData(), fpLen);

    _sendRawMessage(MSG_TRANSCRIPT_FINGERPRINT, p,
                    static_cast<uint32_t>(payload.size()));
}

// FIX 1: classify a normalized rendered line as Claude fullscreen-TUI CHROME
// (input box, status/footer, spinner, separators, hints, counters) so it is
// NEVER chosen as a fingerprint line. Chrome text is NOT present verbatim in the
// .jsonl, so picking it wastes our small line budget and leaves the correct file
// matching only the one real conversation line that happened to slip through
// (the observed score=1 below-floor stall on connect). `n` is already lowercased
// and whitespace-collapsed (single interior spaces, no leading/trailing space).
static bool transcriptLineLooksLikeChrome(const QString &n)
{
    if (n.isEmpty()) return true;

    // 1) Leading box-drawing / bullet glyph -> the input box border or a status
    //    chrome row. (Conversation prose never starts with a box glyph.)
    //    NOTE: '>' is deliberately NOT here — it leads quoted text, REPL prompts
    //    and diff lines, all legitimate conversation.
    const QChar c0 = n.at(0);
    static const QString kLeadMarkers =
        QStringLiteral(u"│┃┌┐└┘├┤┬"
                       u"┴┼╴╶─━╭╮╰"
                       u"╯•·●○✓✗…©");
    if (kLeadMarkers.contains(c0)) return true;

    // 2) Box-drawing / non-letter density. The input box, separator rules and
    //    status bars are dominated by box glyphs, digits, % and punctuation; real
    //    prose is dominated by letters + spaces. Count letters vs. box-drawing.
    int letters = 0, boxDraw = 0;
    for (const QChar &ch : n) {
        if (ch.isLetter()) {
            letters++;
        } else {
            const char16_t u = ch.unicode();
            // Box Drawing (U+2500..257F) and Block Elements (U+2580..259F).
            if (u >= 0x2500 && u <= 0x259F) boxDraw++;
        }
    }
    if (letters == 0) return true;                 // a pure separator / spinner rule
    if (boxDraw >= 2) return true;                 // a framed row (input box / table)
    // Fewer than ~45% letters -> a counter/status/footer line (token counts,
    // "23k tokens", "98% context left", model+branch footers, key hints), not prose.
    if (letters * 100 < n.size() * 45) return true;

    // 3) Known Claude TUI status / footer / hint / spinner phrases. These render
    //    in the bottom band (around the input box) and are pure chrome — match on
    //    a normalized substring so wording/value drift still trips the filter.
    static const char *const kChromeSubstr[] = {
        "esc to interrupt", "ctrl+c to", "ctrl-c to", "press enter",
        "shift+tab", "shift-tab", "tab to", "? for shortcuts", "for shortcuts",
        "tokens left", "tokens used", "context left", "context remaining",
        "% context", "auto-compact", "compacting", "to interrupt",
        "thinking…", "thinking...", "esc to undo", "to cycle",
        "bypassing permissions", "accept edits", "plan mode", "auto-accept",
        "running…", "no, and tell claude", "yes, and don't ask again",
        "do you want to", "approve this", "claude needs your permission",
        "update available", "to send", "newline", "/help for help",
    };
    for (const char *sub : kChromeSubstr) {
        if (n.contains(QLatin1String(sub))) return true;
    }

    // 4) Spinner-word prefixes Claude shows while working ("Thinking", "Forging",
    //    "Pondering", ... followed by an ellipsis). A short single-word line that
    //    ends in an ellipsis is the spinner caption, not conversation.
    if (n.endsWith(QLatin1String("…")) || n.endsWith(QLatin1String("..."))) {
        if (!n.contains(QLatin1Char(' ')))   // single token + ellipsis
            return true;
    }

    return false;
}

QByteArray DaemonClient::buildTranscriptFingerprint(const QString &renderedText)
{
    if (renderedText.isEmpty())
        return QByteArray();

    // Number of distinctive lines to include and minimum normalized length per
    // line (>= 40 chars so each carries enough entropy to be a real match). The
    // daemon enforces the SAME 40-char floor and a >=2 distinct-line bind floor,
    // so the job here is to feed it as many REAL conversation lines as possible.
    constexpr int kMaxLines = 8;     // FIX 1: up from 6 — more chances to clear >=2
    constexpr int kMinLen   = 40;

    const QList<QStringView> rawLines = QStringView(renderedText).split(u'\n');

    // NORMALIZATION PARITY (FIX 1): the daemon owns the ONE canonical normalizer
    // and applies it to BOTH the received fingerprint lines AND the candidate
    // corpus. So we must NOT pre-fold the bytes we put on
    // the wire — sending Qt's Unicode-aware simplified()/toLower() bytes would
    // diverge from the daemon's ASCII-only normalizer on any non-ASCII char and
    // silently kill the match. Instead we send the RAW (un-lowered, un-collapsed)
    // rendered line text; the daemon normalizes it the SAME way it normalizes the
    // corpus, so a screen line substring-matches verbatim. We still use a NORMALIZED
    // copy here purely to DECIDE which lines are distinctive and to de-dup repeated
    // frames — that decision never touches the wire bytes.

    // Strip the leading Claude-TUI gutter from a simplified()/toLower() line so
    // selection ranks by REAL prose, not the marker. The on-screen lines carry
    // '⏺' (assistant bullet), '⎿' (tool result), '※' (recap), '›'/'>' (user),
    // '•'/'-' (bullets), box-drawing, etc. — none of which exist in the .jsonl,
    // so the DAEMON strips them before matching. We mirror that strip HERE purely
    // for the length floor and ranking, so (a) a line that is all-marker-then-
    // short-text isn't picked as "distinctive" only to strip to nothing on the
    // daemon, and (b) ranking measures the prose that will actually match. The
    // WIRE bytes are unaffected — we still send the RAW line (markers and all);
    // the daemon owns the canonical normalize + strip (normalization parity).
    // simplified() has already trimmed leading whitespace, so we only drop the
    // leading run of non-letter/non-digit characters up to the first prose char.
    auto gutterCore = [](const QString &n) -> QString {
        int i = 0;
        while (i < n.size() && !n.at(i).isLetterOrNumber())
            ++i;
        return (i == 0) ? n : n.mid(i);
    };

    // Score a candidate line for how RELIABLY it appears verbatim in the .jsonl:
    // longer, letter-dense lines (assistant prose / user turns) win. Pure-prose
    // lines (high alpha ratio, plenty of words) are the gold standard because
    // claude writes them to the transcript exactly as rendered. Receives the
    // gutter-stripped core so the marker doesn't inflate length/word counts.
    auto distinctiveness = [](const QString &n) -> int {
        int letters = 0, spaces = 0;
        for (const QChar &ch : n) {
            if (ch.isLetter()) letters++;
            else if (ch == QLatin1Char(' ')) spaces++;
        }
        // Base score = length (longer == more entropy == safer substring match),
        // boosted by alpha density and word count, so prose outranks a long but
        // punctuation-heavy path/command line.
        int score = n.size();
        score += letters;                       // favor letter-dense prose
        score += spaces * 2;                    // favor multi-word sentences
        if (letters * 100 >= n.size() * 70)     // very prose-like
            score += 30;
        return score;
    };

    // Build the candidate pool from the WHOLE visible region (FIX 1: not just the
    // bottom, which is the input box). De-dup on the normalized form so repeated
    // frames / wrapped duplicates collapse. Keep RAW text for the wire alongside
    // its normalized form + score for ranking.
    struct Cand { QString raw; QString norm; int score; };
    QList<Cand> pool;
    QSet<QString> seenNorm;
    pool.reserve(rawLines.size());
    for (const QStringView &lv : rawLines) {
        const QString raw = lv.toString();
        const QString collapsed = raw.simplified().toLower();
        // Measure the length floor and rank on the gutter-STRIPPED prose, so a
        // line like "⏺ ok" (long-looking with the marker but tiny prose) is
        // rejected and never strips to nothing on the daemon. Requiring the core
        // alone to clear kMinLen (40) keeps it well above the daemon's 30-char
        // core guard, guaranteeing every selected line stays daemon-eligible.
        const QString core = gutterCore(collapsed);
        if (core.size() < kMinLen)
            continue;
        if (transcriptLineLooksLikeChrome(collapsed))
            continue;
        if (seenNorm.contains(collapsed))
            continue;   // de-dup repeated frames / wrapped copies
        seenNorm.insert(collapsed);
        // Rank by the stripped core's distinctiveness; send the RAW line on the
        // wire (daemon strips its own copy — normalization parity).
        pool.append(Cand{ raw.trimmed(), collapsed, distinctiveness(core) });
    }

    if (pool.isEmpty())
        return QByteArray();

    // Pick the kMaxLines MOST distinctive lines (best chance each is a verbatim
    // substring of the .jsonl), so the correct file reliably clears the daemon's
    // >=2 bind floor on the FIRST poll after attach — no user typing required.
    std::stable_sort(pool.begin(), pool.end(),
                     [](const Cand &a, const Cand &b) { return a.score > b.score; });

    QStringList chosenRaw;
    for (const Cand &c : pool) {
        chosenRaw.append(c.raw);
        if (chosenRaw.size() >= kMaxLines)
            break;
    }

    return chosenRaw.join(QLatin1Char('\n')).toUtf8();
}

void DaemonClient::sendAuthoritativeScrollbackPush(const QByteArray &uuid,
                                                    uint8_t kind,
                                                    uint64_t epoch,
                                                    uint64_t sequence,
                                                    uint64_t appliesAfterOutputSeq,
                                                    const QByteArray &renderedBody)
{
    if (!isConnected()) return;
    if (uuid.size() != static_cast<int>(SESSION_ID_LEN)) return;

    // Skip the daemon round-trip when the daemon doesn't speak the new push
    // shape — older daemons would silently drop it as an unknown message
    // type, with the only effect being a noisy log. Iff the local daemon
    // doesn't carry the cap bit, no remote client can have it either.
    if (!(_capabilities & CAP_AUTHORITATIVE_SCROLLBACK)) return;

    // Wire layout (Mac → daemon):
    //   [36B session_id]
    //   [1B kind][8B epoch][8B sequence][8B applies_after_output_seq]
    //   [rest = rendered cells body, captureRenderedScrollback() format]
    // The daemon forwards the post-session_id blob verbatim to attached
    // REMOTE clients.
    QByteArray payload;
    payload.resize(static_cast<int>(SESSION_ID_LEN +
                                    AUTHORITATIVE_SCROLLBACK_PREFIX_LEN +
                                    renderedBody.size()));
    uint8_t *p = reinterpret_cast<uint8_t *>(payload.data());
    memcpy(p, uuid.constData(), SESSION_ID_LEN);
    p += SESSION_ID_LEN;
    p[0] = kind; ++p;
    write_u64_le(p, epoch); p += 8;
    write_u64_le(p, sequence); p += 8;
    write_u64_le(p, appliesAfterOutputSeq); p += 8;
    if (!renderedBody.isEmpty()) {
        memcpy(p, renderedBody.constData(),
               static_cast<size_t>(renderedBody.size()));
    }

    _sendRawMessage(MSG_PUSH_SCROLLBACK_AUTH,
                    reinterpret_cast<const uint8_t *>(payload.constData()),
                    static_cast<uint32_t>(payload.size()));
}

bool DaemonClient::sendClearHistory(const QByteArray &uuid, uint64_t drawn, const QByteArray &screen)
{
    if (!isConnected() || !(_capabilities2 & CAP2_CLEAR_HISTORY)) return false;
    if (uuid.size() != static_cast<int>(SESSION_ID_LEN)) return false;
    QByteArray payload(CLEAR_HISTORY_HEADER_LEN, Qt::Uninitialized);
    memcpy(payload.data(), uuid.constData(), SESSION_ID_LEN);
    write_u64_le(reinterpret_cast<uint8_t *>(payload.data()) + SESSION_ID_LEN, drawn);
    payload += screen;
    _sendRawMessage(MSG_CLEAR_HISTORY, reinterpret_cast<const uint8_t *>(payload.constData()),
                    static_cast<uint32_t>(payload.size()));
    return true;
}

void DaemonClient::sendActiveScreenSeed(const QByteArray &data)
{
    if (!isConnected()) return;
    if (data.size() < static_cast<int>(SESSION_ID_LEN)) return;
    if (!(_capabilities & CAP_AUTHORITATIVE_SCROLLBACK)) return;

    _sendRawMessage(MSG_PUSH_ACTIVE_SCREEN_SEED_AUTH,
                    reinterpret_cast<const uint8_t *>(data.constData()),
                    static_cast<uint32_t>(data.size()));
}

// ---------------------------------------------------------------
// Receive handling
// ---------------------------------------------------------------

void DaemonClient::_onReadyRead()
{
    if (!_socket) return;

    _recvBuf.append(_socket->readAll());

    // Parse as many complete messages as possible
    while (true) {
        if (static_cast<size_t>(_recvBuf.size()) < HEADER_SIZE)
            break;

        const uint8_t *buf = reinterpret_cast<const uint8_t *>(_recvBuf.constData());
        uint8_t type = buf[0];
        uint32_t payloadLen = read_u32_le(buf + 1);

        // Validate message size
        if (payloadLen > MAX_MESSAGE_SIZE) {
            qWarning() << "DaemonClient: message too large:" << payloadLen;
            _recvBuf.clear();
            _socket->disconnectFromServer();
            return;
        }

        // Check if we have the full message
        size_t totalSize = HEADER_SIZE + payloadLen;
        if (static_cast<size_t>(_recvBuf.size()) < totalSize)
            break;

        // Dispatch the message
        const uint8_t *payload = buf + HEADER_SIZE;
        _dispatchMessage(type, payload, payloadLen);

        // Remove consumed message
        _recvBuf.remove(0, static_cast<int>(totalSize));
    }
}

void DaemonClient::_onDisconnected()
{
    qWarning() << "DaemonClient: disconnected from daemon";
    _heartbeatTimer->stop();
    _authenticated = false;
    _capabilities = 0;
    _capabilities2 = 0;
    _capabilities3 = 0;
    _forgetTabHandovers();
    _forgetAppState();
    _heldNotes.clear();   // their panes send their own again on the next connection
    _migrationsSent.clear();
    _failPendingSessionOps(ERR_INTERNAL_ERROR,
                           QStringLiteral("daemon disconnected"));
    _recvBuf.clear();

    emit disconnected();

    _startReconnectLoop();
}

// ---------------------------------------------------------------
// Reconnection logic
// ---------------------------------------------------------------

void DaemonClient::reconnect()
{
    if (isConnected())
        return;

    // If already retrying, reset the attempt counter (e.g. wake event gives fresh impetus)
    if (_reconnectTimer->isActive()) {
        _reconnectAttempts = 0;
        return;
    }

    // Try immediately, then start the timer for retries
    _reconnectAttempts = 0;
    _reconnecting = true;
    _attemptReconnect();
}

void DaemonClient::_attemptReconnect()
{
    _reconnectAttempts++;

    if (connectToDaemon()) {
        // Success
        _reconnectTimer->stop();
        _reconnecting = false;
        _reconnectAttempts = 0;
        emit reconnected();
        return;
    }

    // Failed — check if we've exhausted retries
    if (_reconnectAttempts >= kMaxReconnectAttempts) {
        _reconnectTimer->stop();
        _reconnecting = false;
        qWarning() << "DaemonClient: giving up after" << kMaxReconnectAttempts
                   << "reconnect attempts";
        // Emit a final connectionError so PersistentPty instances can give up
        emit connectionError(QStringLiteral("Reconnection failed after %1 attempts")
                             .arg(kMaxReconnectAttempts));
    } else if (!_reconnectTimer->isActive()) {
        // First call from reconnect() — start the timer for subsequent retries
        _reconnectTimer->start();
    }
}

void DaemonClient::_startReconnectLoop()
{
    if (_reconnecting || _reconnectTimer->isActive())
        return;

    _reconnectAttempts = 0;
    _reconnecting = true;
    _reconnectTimer->start();
}

// ---------------------------------------------------------------
// Session lookup helper
// ---------------------------------------------------------------

PersistentPty *DaemonClient::_findSession(const uint8_t *payload, uint32_t len,
                                           QByteArray *uuidOut)
{
    if (len < SESSION_ID_LEN)
        return nullptr;
    QByteArray uuid(reinterpret_cast<const char *>(payload),
                    static_cast<int>(SESSION_ID_LEN));
    if (uuidOut)
        *uuidOut = uuid;
    return _sessions.value(uuid, nullptr);
}

// ---------------------------------------------------------------
// Message dispatch
// ---------------------------------------------------------------

void DaemonClient::_dispatchMessage(uint8_t type, const uint8_t *payload, uint32_t len)
{
    switch (type) {

    case MSG_HELLO_OK: {
        // Already handled synchronously in connectToDaemon(), but handle
        // gracefully if received asynchronously.
        if (len >= 9) {
            _capabilities = read_u32_le(payload + 1);
        }
        _capabilities2 = helloOkCapabilities2(payload, len);
        _capabilities3 = helloOkWord(payload, len, TLV_CAPS3) & kAppCapabilities3;
        _authenticated = true;
        break;
    }

    case MSG_CREATE_OK: {
        // [36B uuid][optional 8B created_at]
        if (len < SESSION_ID_LEN) {
            qWarning() << "DaemonClient: CREATE_OK payload too short";
            break;
        }
        QByteArray uuid(reinterpret_cast<const char *>(payload),
                        static_cast<int>(SESSION_ID_LEN));

        // Optional trailing created_at (UNIX seconds) from newer daemons; older
        // daemons send only the 36-byte UUID, leaving createdAt 0.
        qint64 createdAt = 0;
        if (len >= SESSION_ID_LEN + 8)
            createdAt = static_cast<qint64>(read_u64_le(payload + SESSION_ID_LEN));

        // Single-in-flight: this reply belongs to the active session-op.
        PersistentPty *pty = _activeSessionOp.pty;
        if (pty) {
            _sessions.insert(uuid, pty);
            pty->handleCreateOk(uuid, createdAt);
        } else {
            qWarning() << "DaemonClient: CREATE_OK but no active PersistentPty";
        }
        _finishSessionOp();  // advance the queue (LIFO-safe)
        break;
    }

    case MSG_ATTACH_OK: {
        // [36B uuid][2B rows][2B cols][4B replay_size][optional 8B created_at]
        if (len < SESSION_ID_LEN + 8) {
            qWarning() << "DaemonClient: ATTACH_OK payload too short";
            break;
        }
        uint16_t rows = read_u16_le(payload + SESSION_ID_LEN);
        uint16_t cols = read_u16_le(payload + SESSION_ID_LEN + 2);

        // Optional trailing created_at (UNIX seconds) from newer daemons.
        qint64 createdAt = 0;
        if (len >= SESSION_ID_LEN + 8 + 8)
            createdAt = static_cast<qint64>(read_u64_le(payload + SESSION_ID_LEN + 8));

        PersistentPty *pty = _findSession(payload, len);
        if (pty)
            pty->handleAttachOk(rows, cols, createdAt);
        _finishSessionOp();  // advance the queue (LIFO-safe)
        break;
    }

    case MSG_REPLAY_DATA: {
        // [36B uuid][data...]
        PersistentPty *pty = _findSession(payload, len);
        if (!pty) break;
        pty->handleReplayData(payload + SESSION_ID_LEN, len - SESSION_ID_LEN);
        break;
    }

    case MSG_REPLAY_END: {
        // Payload may be empty or contain UUID
        PersistentPty *pty = _findSession(payload, len);
        if (pty) {
            pty->handleReplayEnd();
        } else if (len < SESSION_ID_LEN) {
            // Daemon sends REPLAY_END with empty payload — find from context
            // (the most recently ATTACHed session)
            // For now, broadcast to all sessions; PersistentPty tracks its own state
            for (auto it = _sessions.begin(); it != _sessions.end(); ++it)
                it.value()->handleReplayEnd();
        }
        break;
    }

    case MSG_OUTPUT: {
        // [36B uuid][data...]
        PersistentPty *pty = _findSession(payload, len);
        if (!pty) break;
        pty->handleOutput(reinterpret_cast<const char *>(payload + SESSION_ID_LEN),
                          static_cast<int>(len - SESSION_ID_LEN));
        break;
    }

    case MSG_SESSION_EXITED: {
        // [36B uuid][4B exit_code]
        if (len < SESSION_ID_LEN + 4) {
            qWarning() << "DaemonClient: SESSION_EXITED payload too short";
            break;
        }
        PersistentPty *pty = _findSession(payload, len);
        if (pty)
            pty->handleSessionExited(static_cast<int>(read_u32_le(payload + SESSION_ID_LEN)));
        break;
    }

    case MSG_DETACH_OK: {
        PersistentPty *pty = _findSession(payload, len);
        if (pty)
            pty->handleDetachOk();
        break;
    }

    case MSG_DESTROY_OK: {
        PersistentPty *pty = _findSession(payload, len);
        if (pty)
            pty->handleDestroyOk();
        break;
    }

    case MSG_FG_PROCESS_UPDATE: {
        // [36B uuid][4B pid]
        if (len < SESSION_ID_LEN + 4) {
            qWarning() << "DaemonClient: FG_PROCESS_UPDATE payload too short";
            break;
        }
        PersistentPty *pty = _findSession(payload, len);
        if (pty)
            pty->handleFgProcessUpdate(static_cast<int>(read_u32_le(payload + SESSION_ID_LEN)));
        break;
    }

    case MSG_FG_PROCESS_INFO: {
        // [36B uuid][4B pid][2B name_len][name][2B cwd_len][cwd]
        if (len < SESSION_ID_LEN + 4) {
            qWarning() << "DaemonClient: FG_PROCESS_INFO payload too short";
            break;
        }
        PersistentPty *pty = _findSession(payload, len);
        if (!pty) break;

        uint32_t pid = read_u32_le(payload + SESSION_ID_LEN);
        size_t pos = SESSION_ID_LEN + 4;
        const char *nameStr = nullptr;
        uint16_t nameLen = 0;
        size_t consumed = 0;
        QString name, cwd;

        if (read_string(payload + pos, len - pos, &nameStr, &nameLen, &consumed)) {
            name = QString::fromUtf8(nameStr, nameLen);
            pos += consumed;
        }
        const char *cwdStr = nullptr;
        uint16_t cwdLen = 0;
        if (read_string(payload + pos, len - pos, &cwdStr, &cwdLen, &consumed))
            cwd = QString::fromUtf8(cwdStr, cwdLen);

        pty->handleFgProcessInfo(static_cast<int>(pid), name, cwd);
        break;
    }

    case MSG_SIGNAL_OK: {
        // No-op
        break;
    }

    case MSG_ERROR: {
        // [1B error_code][2B msg_len][msg...]
        if (len < 1) {
            qWarning() << "DaemonClient: ERROR payload empty";
            break;
        }
        uint8_t errorCode = payload[0];
        QString errorMsg;
        if (len >= 3) {
            uint16_t msgLen = read_u16_le(payload + 1);
            if (3 + msgLen <= len)
                errorMsg = QString::fromUtf8(
                    reinterpret_cast<const char *>(payload + 3), msgLen);
        }

        qWarning() << "DaemonClient: daemon error code=" << errorCode
                    << "msg=" << errorMsg;

        // Route the error to the in-flight session-op — EXCEPT a stray
        // ERR_SESSION_NOT_FOUND that arrives while a CREATE is in flight. A
        // CREATE references no existing session, so it can NEVER legitimately
        // receive SESSION_NOT_FOUND; such an error is a misrouted reply to a
        // fire-and-forget op (resize/termios/detach/...) issued for a session
        // id that died across a daemon restart. MSG_ERROR carries no session
        // id, so without this guard the stray error is mis-attributed to the
        // active CREATE, which then fails → the tab falls back to a local pty
        // while the CREATE's real CREATE_OK arrives ownerless (an orphan daemon
        // session). Ignore it and leave the CREATE waiting for its own reply.
        // (ATTACH ops legitimately fail on SESSION_NOT_FOUND — their own
        // session really is gone — so they are routed as before.)
        if (_sessionOpInFlight) {
            const bool strayCreateError =
                errorCode == ERR_SESSION_NOT_FOUND &&
                (_activeSessionOp.type == SessionOp::Create ||
                 _activeSessionOp.type == SessionOp::CreateWithScrollback);
            if (!strayCreateError) {
                if (_activeSessionOp.pty)
                    _activeSessionOp.pty->handleError(errorCode, errorMsg);
                _finishSessionOp();  // advance the queue (LIFO-safe)
            }
        }
        break;
    }

    case MSG_PONG: {
        // PONG received — heartbeat acknowledged, reset timer
        _heartbeatTimer->start();
        break;
    }

    case MSG_LIST_OK: {
        // [2B count] then per session:
        //   [36B id][1B alive][2B rows][2B cols][str shell][str cwd]
        //   [8B created_at][8B detached_at][1B has_client]
        if (len < 2) break;
        uint16_t count = read_u16_le(payload);
        size_t pos = 2;
        QList<DaemonSessionInfo> sessions;
        for (uint16_t i = 0; i < count; i++) {
            if (pos + SESSION_ID_LEN + 1 + 4 > len) break;
            DaemonSessionInfo info;
            info.sessionId = QByteArray(reinterpret_cast<const char *>(payload + pos),
                                         static_cast<int>(SESSION_ID_LEN));
            pos += SESSION_ID_LEN;
            info.alive = payload[pos++] != 0;
            info.rows = read_u16_le(payload + pos); pos += 2;
            info.cols = read_u16_le(payload + pos); pos += 2;
            const char *str; uint16_t slen; size_t consumed;
            if (!read_string(payload + pos, len - pos, &str, &slen, &consumed)) break;
            info.shell = QString::fromUtf8(str, slen); pos += consumed;
            if (!read_string(payload + pos, len - pos, &str, &slen, &consumed)) break;
            info.cwd = QString::fromUtf8(str, slen); pos += consumed;
            if (pos + 17 > len) break;
            info.createdAt = static_cast<qint64>(read_u64_le(payload + pos)); pos += 8;
            info.detachedAt = static_cast<qint64>(read_u64_le(payload + pos)); pos += 8;
            info.hasClient = payload[pos++] != 0;
            sessions.append(info);
        }
        emit listResult(sessions);
        break;
    }

    case MSG_PAIRING_CODE: {
        // [6B code][8B expires_at]
        if (len < PAIRING_CODE_LEN + 8) {
            qWarning() << "DaemonClient: PAIRING_CODE payload too short";
            break;
        }
        QString code = QString::fromLatin1(
            reinterpret_cast<const char *>(payload), PAIRING_CODE_LEN);
        qint64 expiresAt = static_cast<qint64>(read_u64_le(payload + PAIRING_CODE_LEN));
        emit pairingCodeReceived(code, expiresAt);
        break;
    }

    case MSG_REMOTE_STATUS: {
        // [1B enabled][2B remote_client_count]
        if (len < 3) {
            qWarning() << "DaemonClient: REMOTE_STATUS payload too short";
            break;
        }
        bool enabled = payload[0] != 0;
        int count = static_cast<int>(read_u16_le(payload + 1));
        emit remoteStatusReceived(enabled, count);
        break;
    }

    case MSG_REMOTE_CLIENTS: {
        // [2B count][per client: 4B fd, 2B+device_name, 2B+device_id, 8B connected_since, 2B attached_session_count]
        if (len < 2) break;
        uint16_t count = read_u16_le(payload);
        size_t pos = 2;
        QVariantList clients;
        for (uint16_t i = 0; i < count; i++) {
            if (pos + 4 > len) break;
            QVariantMap entry;
            int fd = static_cast<int>(read_u32_le(payload + pos));
            pos += 4;
            entry[QStringLiteral("fd")] = fd;

            const char *str; uint16_t slen; size_t consumed;
            if (!read_string(payload + pos, len - pos, &str, &slen, &consumed)) break;
            entry[QStringLiteral("deviceName")] = QString::fromUtf8(str, slen);
            pos += consumed;

            if (!read_string(payload + pos, len - pos, &str, &slen, &consumed)) break;
            entry[QStringLiteral("deviceId")] = QString::fromUtf8(str, slen);
            pos += consumed;

            if (pos + 10 > len) break;
            qint64 connectedSince = static_cast<qint64>(read_u64_le(payload + pos));
            pos += 8;
            entry[QStringLiteral("connectedSince")] = connectedSince;

            int attachedSessions = static_cast<int>(read_u16_le(payload + pos));
            pos += 2;
            entry[QStringLiteral("attachedSessions")] = attachedSessions;

            clients.append(entry);
        }
        emit remoteClientsReceived(clients);
        break;
    }

    case MSG_PAIRED_DEVICES: {
        // [2B count][per device: 2B+device_id, 2B+device_name, 8B paired_at, 8B last_seen,
        //   1B connected, 8B connected_since, 2B attached_sessions, 4B fd, 2B+custom_name]
        // device_name is the name the device gave itself, custom_name the one the
        // person gave it on this Mac (empty: none); deviceName below is the one
        // the Mac shows, as the daemon does (auth_display_name).
        if (len < 2) break;
        uint16_t count = read_u16_le(payload);
        size_t pos = 2;
        QVariantList devices;
        for (uint16_t i = 0; i < count; i++) {
            QVariantMap entry;
            const char *str; uint16_t slen; size_t consumed;

            if (!read_string(payload + pos, len - pos, &str, &slen, &consumed)) break;
            entry[QStringLiteral("deviceId")] = QString::fromUtf8(str, slen);
            pos += consumed;

            if (!read_string(payload + pos, len - pos, &str, &slen, &consumed)) break;
            const QString ownName = QString::fromUtf8(str, slen);
            entry[QStringLiteral("ownName")] = ownName;
            pos += consumed;

            if (pos + 31 > len) break;  // 8+8+1+8+2+4 = 31
            entry[QStringLiteral("pairedAt")] = static_cast<qint64>(read_u64_le(payload + pos));
            pos += 8;
            entry[QStringLiteral("lastSeen")] = static_cast<qint64>(read_u64_le(payload + pos));
            pos += 8;
            entry[QStringLiteral("connected")] = (payload[pos++] != 0);
            entry[QStringLiteral("connectedSince")] = static_cast<qint64>(read_u64_le(payload + pos));
            pos += 8;
            entry[QStringLiteral("attachedSessions")] = static_cast<int>(read_u16_le(payload + pos));
            pos += 2;
            entry[QStringLiteral("fd")] = static_cast<int>(read_u32_le(payload + pos));
            pos += 4;

            if (!read_string(payload + pos, len - pos, &str, &slen, &consumed)) break;
            const QString customName = QString::fromUtf8(str, slen);
            entry[QStringLiteral("customName")] = customName;
            entry[QStringLiteral("deviceName")] = customName.isEmpty() ? ownName : customName;
            pos += consumed;

            devices.append(entry);
        }

        // Then [1B state][2B+error][2B n] n x {[2B+id][2B+name]}: how far the
        // daemon's saved list lags this one. Absent from older daemons.
        int storeState = PAIRED_STORE_SAVED;
        QString storeError;
        QVariantList unsaved;
        const char *str; uint16_t slen; size_t consumed;
        if (devices.size() == count && pos < len) {
            storeState = payload[pos++];
            if (read_string(payload + pos, len - pos, &str, &slen, &consumed)) {
                storeError = QString::fromUtf8(str, slen);
                pos += consumed;
                const uint16_t n = pos + 2 <= len ? read_u16_le(payload + pos) : 0;
                pos += 2;
                for (uint16_t i = 0; i < n; i++) {
                    QVariantMap entry;
                    if (!read_string(payload + pos, len - pos, &str, &slen, &consumed)) break;
                    entry[QStringLiteral("deviceId")] = QString::fromUtf8(str, slen);
                    pos += consumed;
                    if (!read_string(payload + pos, len - pos, &str, &slen, &consumed)) break;
                    entry[QStringLiteral("deviceName")] = QString::fromUtf8(str, slen);
                    pos += consumed;
                    unsaved.append(entry);
                }
            }
        }
        emit pairedDevicesReceived(devices);
        emit pairedDevicesStoreReceived(storeState, storeError, unsaved);
        break;
    }

    case MSG_PAIRING_USED: {
        // Empty: the device is paired. Otherwise [1B outcome][2B+name][2B+error].
        emit pairingUsed();
        if (len >= 1 && payload[0] != PAIRING_PAIRED) {
            QString name, error;
            const char *str; uint16_t slen; size_t consumed;
            if (read_string(payload + 1, len - 1, &str, &slen, &consumed)) {
                name = QString::fromUtf8(str, slen);
                const size_t pos = 1 + consumed;
                if (read_string(payload + pos, len - pos, &str, &slen, &consumed))
                    error = QString::fromUtf8(str, slen);
            }
            emit pairingFailed(payload[0], name, error);
        }
        break;
    }

    case MSG_FONT_DATA_REQ: {
        // [36B session_id][2B fontName_len][fontName UTF-8]
        if (len < SESSION_ID_LEN) {
            break;
        }
        PersistentPty *pty = _findSession(payload, len);
        if (pty) {
            // Parse the font name from the payload
            size_t pos = SESSION_ID_LEN;
            const char *nameStr = nullptr;
            uint16_t nameLen = 0;
            size_t consumed = 0;
            QString fontName;
            if (read_string(payload + pos, len - pos, &nameStr, &nameLen, &consumed))
                fontName = QString::fromUtf8(nameStr, nameLen);
            pty->handleFontDataRequest(fontName);
        }
        break;
    }

    case MSG_SESSION_META: {
        // Incoming meta from another client (e.g. remote client renamed a tab/window).
        // Wire format: [36B session_id][4B window_id][2B tab_index]
        //              [2B title_len][title][2B win_title_len][win_title]
        //              [2B display_title_len][display_title]   (optional)
        if (len < SESSION_ID_LEN + 4 + 2 + 2) break;
        QString sessionId = QString::fromLatin1(
            reinterpret_cast<const char *>(payload),
            static_cast<int>(SESSION_ID_LEN));
        const uint8_t *p = payload + SESSION_ID_LEN;
        // window_id / tab_index: the Mac owns its own layout, but a remote
        // client may REQUEST a tab position (by drag-reordering its tabs).
        // Surfaced on a separate signal; the title fields below are unaffected.
        const quint32 metaWindowId = read_u32_le(p); p += 4;
        const quint16 metaTabIndex = read_u16_le(p); p += 2;

        // Read custom_title
        uint16_t titleLen = read_u16_le(p); p += 2;
        if (titleLen > 255) titleLen = 255;
        QString customTitle;
        if (titleLen > 0 && (p + titleLen <= payload + len))
            customTitle = QString::fromUtf8(
                reinterpret_cast<const char *>(p), titleLen);
        p += titleLen;

        // Read custom_window_title (optional, backwards compat)
        QString customWindowTitle;
        size_t consumed = static_cast<size_t>(p - payload);
        if (consumed + 2 <= len) {
            uint16_t wtLen = read_u16_le(p); p += 2;
            if (wtLen > 255) wtLen = 255;
            if (p + wtLen <= payload + len)
                customWindowTitle = QString::fromUtf8(
                    reinterpret_cast<const char *>(p), wtLen);
        }

        emit sessionMetaReceived(sessionId, customTitle, customWindowTitle);
        emit sessionTabPositionReceived(sessionId, metaWindowId, metaTabIndex);
        break;
    }

    case MSG_NOTE_PREFS: {
        // [1B flags] -- another client changed a shared note preference.
        if (len < 1) break;
        emit notePrefsReceived(payload[0]);
        break;
    }

    case MSG_TAB_PREF_SET: {
        // [1B pref][1B on][2B len][device name] -- a paired device asks to turn
        // one of the switches for AI tools on or off.
        if (len < 4) break;
        const uint16_t nameLen = read_u16_le(payload + 2);
        if (4u + nameLen > len) break;
        emit tabPrefChangeRequested(payload[0], payload[1] != 0,
                                    QString::fromUtf8(reinterpret_cast<const char *>(payload + 4), nameLen));
        break;
    }

    case MSG_TAB_RULE_SET:
    case MSG_AUTO_ANSWER_PHRASE_SET: {
        // [2B len][id][1B on][2B len][device name] -- a paired device asks to tick
        // or untick one row of the question list, or to turn one trigger phrase's
        // default on or off.
        if (len < 2) break;
        const uint16_t idLen = read_u16_le(payload);
        if (2u + idLen + 1 + 2 > len) break;
        const uint16_t nameLen = read_u16_le(payload + 2 + idLen + 1);
        if (2u + idLen + 1 + 2 + nameLen > len) break;
        const QString id = QString::fromUtf8(reinterpret_cast<const char *>(payload + 2), idLen);
        const bool on = payload[2 + idLen] != 0;
        const QString deviceName =
            QString::fromUtf8(reinterpret_cast<const char *>(payload + 2 + idLen + 1 + 2), nameLen);
        if (type == MSG_TAB_RULE_SET)
            emit tabRuleChangeRequested(id, on, deviceName);
        else
            emit autoAnswerPhraseChangeRequested(id, on, deviceName);
        break;
    }

    case MSG_PANE_RENAME: {
        // [36B session_id][2B name_len][name UTF-8] -- a remote client named one
        // pane, or reset its name with an empty one. The daemon has checked the
        // name and cut it to PANE_NAME_MAX bytes; it is cut here too, so no daemon
        // can hand a pane a longer one.
        if (len < SESSION_ID_LEN + 2 || len != SESSION_ID_LEN + 2u + read_u16_le(payload + SESSION_ID_LEN)) {
            qWarning() << "DaemonClient: PANE_RENAME payload has invalid size";
            break;
        }
        const QString sessionId = QString::fromLatin1(reinterpret_cast<const char *>(payload),
                                                      static_cast<int>(SESSION_ID_LEN));
        const QString name = QString::fromUtf8(
            utf8Prefix(QString::fromUtf8(reinterpret_cast<const char *>(payload + SESSION_ID_LEN + 2),
                                         read_u16_le(payload + SESSION_ID_LEN)),
                       static_cast<int>(PANE_NAME_MAX)));
        emit paneRenameRequested(sessionId, name);
        break;
    }

    case MSG_PANE_SPLIT: {
        // [36B session_id][1B direction] -- a remote client split one pane. The
        // direction is passed on unchecked, as MSG_PANE_OPEN_REQ's is.
        if (len != PANE_SPLIT_LEN) {
            qWarning() << "DaemonClient: PANE_SPLIT payload has invalid size";
            break;
        }
        const QString sessionId = QString::fromLatin1(reinterpret_cast<const char *>(payload),
                                                      static_cast<int>(SESSION_ID_LEN));
        emit paneSplitRequested(sessionId, payload[SESSION_ID_LEN]);
        break;
    }

    case MSG_PANE_AI_RESUME:
    case MSG_PANE_AI_ANSWER: {
        // [4B request_id][36B session_id][1B choice or answer][1B len][ai_id],
        // exactly PANE_AI_REQ_FIXED + len bytes. Only a daemon that granted the
        // message's bit forwards one; from any other it is not this message. A
        // request that does not read whole is dropped unanswered: the remote
        // client hears REMOTE_ACTION_UNKNOWN at the daemon's deadline.
        const bool resume = type == MSG_PANE_AI_RESUME;
        if (!(_capabilities2 & (resume ? CAP2_PANE_AI_RESUME : CAP2_PANE_AI_ASK))) break;
        const char *name = resume ? "PANE_AI_RESUME" : "PANE_AI_ANSWER";
        if (len < PANE_AI_REQ_FIXED || len != PANE_AI_REQ_FIXED + payload[PANE_AI_REQ_FIXED - 1]) {
            qWarning() << "DaemonClient:" << name << "payload has invalid size";
            break;
        }
        const quint32 requestId = read_u32_le(payload);
        const QString sessionId = QString::fromLatin1(reinterpret_cast<const char *>(payload + 4),
                                                      static_cast<int>(SESSION_ID_LEN));
        const uint8_t pick = payload[4 + SESSION_ID_LEN];
        const bool pickOk = resume ? pick >= PANE_AI_RESUME_HERE && pick <= PANE_AI_RESUME_PANE_DOWN
                                   : pick == PANE_AI_ANSWER_QUIT_AI || pick == PANE_AI_ANSWER_UPDATE;
        // The ai id as the daemon reads one: 1..TAB_AI_ID_MAX bytes of
        // printable ASCII without a space.
        const uint32_t idLen = payload[PANE_AI_REQ_FIXED - 1];
        bool idOk = idLen >= 1 && idLen <= TAB_AI_ID_MAX;
        for (uint32_t i = 0; idOk && i < idLen; ++i)
            idOk = payload[PANE_AI_REQ_FIXED + i] > 0x20 && payload[PANE_AI_REQ_FIXED + i] < 0x7f;
        if (requestId == 0 || !isLowercaseUuid(sessionId) || !pickOk || !idOk) {
            qWarning() << "DaemonClient:" << name << "request is malformed";
            break;
        }
        const QString aiId = QString::fromLatin1(reinterpret_cast<const char *>(payload + PANE_AI_REQ_FIXED),
                                                 static_cast<int>(idLen));
        _rememberRemoteAction(requestId);
        if (resume)
            emit paneAiResumeRequested(requestId, sessionId, pick, aiId);
        else
            emit paneAiAnswerRequested(requestId, sessionId, pick == PANE_AI_ANSWER_UPDATE, aiId);
        break;
    }

    case MSG_CLOSED_TAB_REOPEN:
    case MSG_CLOSED_TAB_DELETE: {
        // [4B request_id][36B closed_id], exactly CLOSED_TAB_REOPEN_LEN bytes;
        // granted, checked and dropped as the two above.
        const bool reopen = type == MSG_CLOSED_TAB_REOPEN;
        if (!(_capabilities2 & (reopen ? CAP2_CLOSED_TABS : CAP2_CLOSED_TAB_DELETE))) break;
        const char *name = reopen ? "CLOSED_TAB_REOPEN" : "CLOSED_TAB_DELETE";
        if (len != CLOSED_TAB_REOPEN_LEN) {
            qWarning() << "DaemonClient:" << name << "payload has invalid size";
            break;
        }
        const quint32 requestId = read_u32_le(payload);
        const QString closedId = QString::fromLatin1(reinterpret_cast<const char *>(payload + 4),
                                                     static_cast<int>(SESSION_ID_LEN));
        if (requestId == 0 || !isLowercaseUuid(closedId)) {
            qWarning() << "DaemonClient:" << name << "request is malformed";
            break;
        }
        _rememberRemoteAction(requestId);
        if (reopen)
            emit closedTabReopenRequested(requestId, closedId);
        else
            emit closedTabDeleteRequested(requestId, closedId);
        break;
    }

    case MSG_REMOTE_BROWSER_REQ: {
        // [4B request_id][1B action][36B session_id][36B browser_id][2B len][url],
        // exactly REMOTE_BROWSER_REQ_FIXED + len bytes; granted, checked and
        // dropped as the ones above. Each id and the url as the action takes
        // them: an id it does not take is NULs, a url it does not take empty.
        if (!(_capabilities2 & CAP2_REMOTE_BROWSER)) break;
        if (len < REMOTE_BROWSER_REQ_FIXED
            || len != REMOTE_BROWSER_REQ_FIXED + read_u16_le(payload + REMOTE_BROWSER_REQ_FIXED - 2)) {
            qWarning() << "DaemonClient: REMOTE_BROWSER_REQ payload has invalid size";
            break;
        }
        const quint32 requestId = read_u32_le(payload);
        const quint8 action = payload[4];
        const QString sessionId = checkedTabAt(payload + 5);
        const QString browserId = checkedTabAt(payload + 5 + SESSION_ID_LEN);
        const uint8_t *url = payload + REMOTE_BROWSER_REQ_FIXED;
        const uint32_t urlLen = len - REMOTE_BROWSER_REQ_FIXED;
        const bool open = action == REMOTE_BROWSER_OPEN;
        const bool idsOk = open ? isLowercaseUuid(sessionId) && browserId.isEmpty()
                                : sessionId.isEmpty() && isLowercaseUuid(browserId);
        const bool urlOk = action == REMOTE_BROWSER_CLOSE ? urlLen == 0
                         : urlLen == 0 ? open : remote_browser_url_ok(url, urlLen);
        if (requestId == 0 || action < REMOTE_BROWSER_OPEN || action > REMOTE_BROWSER_CLOSE || !idsOk || !urlOk) {
            qWarning() << "DaemonClient: REMOTE_BROWSER_REQ request is malformed";
            break;
        }
        _rememberRemoteAction(requestId);
        emit remoteBrowserRequested(requestId, action, sessionId, browserId,
                                    QString::fromLatin1(reinterpret_cast<const char *>(url), static_cast<int>(urlLen)));
        break;
    }

    case MSG_CHAT_OPEN:
    case MSG_CHAT_CLOSE: {
        // [36B session_id], and the JSON of an open.
        if (!(_capabilities2 & CAP2_CHAT_FEED)) break;
        const bool open = type == MSG_CHAT_OPEN;
        const QString sessionId = len >= SESSION_ID_LEN ? checkedTabAt(payload) : QString();
        if (!isLowercaseUuid(sessionId) || (open ? len == SESSION_ID_LEN : len != SESSION_ID_LEN)) {
            qWarning() << "DaemonClient: a chat's open or close is malformed";
            break;
        }
        if (open)
            emit chatOpenRequested(sessionId, QString::fromUtf8(reinterpret_cast<const char *>(payload + SESSION_ID_LEN),
                                                                static_cast<qsizetype>(len - SESSION_ID_LEN)));
        else
            emit chatCloseRequested(sessionId);
        break;
    }

    case MSG_CHAT_ACTION: {
        // [4B request_id][36B session_id][1B action][JSON]
        if (!(_capabilities2 & CAP2_CHAT_FEED)) break;
        const quint32 requestId = len > CHAT_ACTION_FIXED ? read_u32_le(payload) : 0;
        const QString sessionId = requestId != 0 ? checkedTabAt(payload + 4) : QString();
        if (!isLowercaseUuid(sessionId)) {
            qWarning() << "DaemonClient: CHAT_ACTION request is malformed";
            break;
        }
        _rememberRemoteAction(requestId);
        emit chatActionRequested(requestId, sessionId, payload[4 + SESSION_ID_LEN],
                                 QString::fromUtf8(reinterpret_cast<const char *>(payload + CHAT_ACTION_FIXED),
                                                   static_cast<qsizetype>(len - CHAT_ACTION_FIXED)));
        break;
    }

    case MSG_REMOTE_BROWSING_REQ: {
        // [4B request_id][1B op][1B len][id][1B len][folder_id][2B index]
        // [2B len][text][2B len][url], exactly REMOTE_BROWSING_REQ_FIXED + the
        // four lengths; granted, checked and dropped as the ones above. A
        // field the op does not take is empty, and index 0.
        if (!(_capabilities2 & CAP2_REMOTE_BROWSING)) break;
        if (len < REMOTE_BROWSING_REQ_FIXED) {
            qWarning() << "DaemonClient: REMOTE_BROWSING_REQ payload has invalid size";
            break;
        }
        const uint8_t *at = payload + 5;
        const uint8_t *end = payload + len;
        const auto field = [&](size_t width, const uint8_t *&data, size_t &size) {
            if (static_cast<size_t>(end - at) < width) return false;
            size = width == 1 ? at[0] : read_u16_le(at);
            at += width;
            if (static_cast<size_t>(end - at) < size) return false;
            data = at;
            at += size;
            return true;
        };
        const uint8_t *id = nullptr, *folder = nullptr, *text = nullptr, *url = nullptr;
        size_t idLen = 0, folderLen = 0, textLen = 0, urlLen = 0;
        quint16 index = 0;
        bool sized = field(1, id, idLen) && field(1, folder, folderLen) && end - at >= 2;
        if (sized) {
            index = read_u16_le(at);
            at += 2;
            sized = field(2, text, textLen) && field(2, url, urlLen) && at == end;
        }
        if (!sized) {
            qWarning() << "DaemonClient: REMOTE_BROWSING_REQ payload has invalid size";
            break;
        }
        const quint32 requestId = read_u32_le(payload);
        const quint8 op = payload[4];
        // What each op takes: id, folder id, index, text (and whether it may
        // be empty), url.
        bool takesId = false, takesFolder = false, takesIndex = false, takesText = false, textEmptyOk = false;
        bool takesUrl = false, known = true;
        switch (op) {
        case BROWSING_ADD_BOOKMARK:    takesUrl = takesText = textEmptyOk = takesFolder = true; break;
        case BROWSING_REMOVE_BOOKMARK: takesUrl = true; break;
        case BROWSING_RENAME:          takesId = takesText = true; break;
        case BROWSING_ADD_FOLDER:      takesText = takesFolder = true; break;
        case BROWSING_DELETE:          takesId = true; break;
        case BROWSING_MOVE:            takesId = takesFolder = takesIndex = true; break;
        default:                       known = false; break;
        }
        // An id or folder id the op does not take, or the top level's, is empty.
        const bool fieldsOk = (idLen == 0 || browsing_id_ok(id, idLen))
            && (folderLen == 0 || browsing_id_ok(folder, folderLen))
            && browsingTextOk(text, textLen)
            && (urlLen == 0 || remote_browser_url_ok(url, urlLen))
            && (takesId ? idLen > 0 : idLen == 0)
            && (takesFolder || folderLen == 0)
            && (takesIndex || index == 0)
            && (takesText ? (textEmptyOk || textLen > 0) : textLen == 0)
            && (takesUrl ? urlLen > 0 : urlLen == 0);
        if (requestId == 0 || !known || !fieldsOk) {
            qWarning() << "DaemonClient: REMOTE_BROWSING_REQ request is malformed";
            break;
        }
        const auto latin1 = [](const uint8_t *data, size_t size) {
            return QString::fromLatin1(reinterpret_cast<const char *>(data), static_cast<qsizetype>(size));
        };
        _rememberRemoteAction(requestId);
        emit remoteBrowsingRequested(requestId, op, latin1(id, idLen), latin1(folder, folderLen), index,
                                     QString::fromUtf8(reinterpret_cast<const char *>(text),
                                                       static_cast<qsizetype>(textLen)),
                                     latin1(url, urlLen));
        break;
    }

    case MSG_PROFILE_SELECT: {
        // [36B session_id][4B list_version][2B profile_index]
        if (len < SESSION_ID_LEN + 4 + 2) {
            qWarning() << "DaemonClient: PROFILE_SELECT payload too short";
            break;
        }
        QString sessionId = QString::fromLatin1(
            reinterpret_cast<const char *>(payload), SESSION_ID_LEN);
        uint32_t listVersion = read_u32_le(payload + SESSION_ID_LEN);
        uint16_t profileIndex = read_u16_le(payload + SESSION_ID_LEN + 4);
        emit profileSelectRequested(sessionId, static_cast<int>(profileIndex),
                                     static_cast<quint32>(listVersion));
        break;
    }

    case MSG_WINDOW_CONTROL_REQ: {
        // [1B action][4B target_window_id][2B target_tab_index]
        // CLOSE_PANE / DETACH_PANE append [36B session_id] -- the header alone
        // cannot name one pane of several. The daemon applies the same per-action
        // rule; this check previously demanded exactly 7 bytes and so REJECTED
        // both pane actions before the session id could be read, which is why
        // they worked from the Mac's own menus but silently did nothing when sent
        // from a remote client.
        const bool paneAction = payload && len >= 1 &&
                                (payload[0] == WINDOW_CONTROL_CLOSE_PANE ||
                                 payload[0] == WINDOW_CONTROL_DETACH_PANE);
        // A daemon that granted CAP2_CONTROL_ORIGIN ends CLOSE_TAB and CLOSE_PANE
        // with who asked, and only such a daemon: a person on a paired device
        // goes past the app's own refusal, so nothing else may say so.
        const bool withOrigin = (_capabilities2 & CAP2_CONTROL_ORIGIN) && payload && len >= 1 &&
                                (payload[0] == WINDOW_CONTROL_CLOSE_TAB ||
                                 payload[0] == WINDOW_CONTROL_CLOSE_PANE);
        const quint32 originLen = withOrigin ? 1 : 0;
        // A daemon that granted CAP2_APP_TAB_CHECK puts the tab it judged the
        // close in after the session of every CLOSE_TAB that names one and of
        // every CLOSE_PANE (80 bytes). DETACH_PANE keeps its layout.
        const bool tabChecked = (_capabilities2 & CAP2_APP_TAB_CHECK) && payload && len >= 1 &&
                                (payload[0] == WINDOW_CONTROL_CLOSE_TAB ||
                                 payload[0] == WINDOW_CONTROL_CLOSE_PANE);
        const quint32 checkedLen = tabChecked ? SESSION_ID_LEN : 0;
        // One that granted CAP2_ORCHESTRATOR puts whose helper asked after that.
        const quint32 requesterLen = tabChecked && (_capabilities2 & CAP2_ORCHESTRATOR) ? SESSION_ID_LEN : 0;
        // CLOSE_TAB may name its tab by a session in it as well: a position goes
        // stale the moment an earlier tab closes, and a close sent before the new
        // positions arrive would land on the wrong tab.
        const bool tabBySession = payload && payload[0] == WINDOW_CONTROL_CLOSE_TAB &&
                                  len == 1 + 4 + 2 + SESSION_ID_LEN + checkedLen + requesterLen + originLen;
        const quint32 expectedLen = ((paneAction || tabBySession)
                                         ? (1 + 4 + 2 + SESSION_ID_LEN + checkedLen + requesterLen)
                                         : (1 + 4 + 2)) + originLen;
        if (len != expectedLen) {
            qWarning() << "DaemonClient: WINDOW_CONTROL_REQ payload has invalid size";
            break;
        }

        quint8 action = payload[0];
        quint32 targetWindowId = read_u32_le(payload + 1);
        quint16 targetTabIndex = read_u16_le(payload + 5);
        // CLOSE_PANE and DETACH_PANE append the pane's session id, and CLOSE_TAB
        // may; the other actions do not.
        QString targetSessionId;
        if ((action == WINDOW_CONTROL_CLOSE_PANE || action == WINDOW_CONTROL_DETACH_PANE ||
             action == WINDOW_CONTROL_CLOSE_TAB) && len >= 7 + SESSION_ID_LEN)
            targetSessionId = QString::fromLatin1(
                reinterpret_cast<const char *>(payload + 7),
                static_cast<int>(SESSION_ID_LEN));
        const quint8 origin = withOrigin ? payload[len - 1] : 0;
        const QString expectedTabId = (tabChecked && !targetSessionId.isEmpty())
                                          ? checkedTabAt(payload + 7 + SESSION_ID_LEN) : QString();
        const QString requester = (requesterLen && !targetSessionId.isEmpty())
                                      ? checkedTabAt(payload + 7 + SESSION_ID_LEN + checkedLen) : QString();
        emit windowControlRequested(action, targetWindowId, targetTabIndex, targetSessionId, origin,
                                    expectedTabId, requester);
        break;
    }

    case MSG_TAB_OPEN_REQ: {
        // [4B request_id][36B origin_session][2B cwd_len][cwd][2B cmd_len][cmd]
        // [2B title_len][title], then [36B requester] from a daemon that granted
        // CAP2_ORCHESTRATOR: the tab whose helper asked.
        // The daemon has already resolved the origin to a real session id and put
        // its own request id on this, so both fields are taken as they come.
        const quint32 requesterLen = (_capabilities2 & CAP2_ORCHESTRATOR) ? SESSION_ID_LEN : 0;
        const quint32 fixed = 4 + SESSION_ID_LEN + 2;
        if (len < fixed) {
            qWarning() << "DaemonClient: TAB_OPEN_REQ payload has invalid size";
            break;
        }
        const quint32 requestId = read_u32_le(payload);
        const QString originSessionId = QString::fromLatin1(
            reinterpret_cast<const char *>(payload + 4), static_cast<int>(SESSION_ID_LEN));
        const quint32 folderLen = read_u16_le(payload + 4 + SESSION_ID_LEN);
        if (len < fixed + folderLen + 2) {
            qWarning() << "DaemonClient: TAB_OPEN_REQ folder runs past the payload";
            break;
        }
        const quint32 commandLen = read_u16_le(payload + fixed + folderLen);
        const quint32 titleAt = fixed + folderLen + 2 + commandLen;
        if (len < titleAt + 2) {
            qWarning() << "DaemonClient: TAB_OPEN_REQ command runs past the payload";
            break;
        }
        const quint32 titleLen = read_u16_le(payload + titleAt);
        if (len != titleAt + 2 + titleLen + requesterLen) {
            qWarning() << "DaemonClient: TAB_OPEN_REQ title runs past the payload";
            break;
        }
        const QString folder = QString::fromUtf8(
            reinterpret_cast<const char *>(payload + fixed), static_cast<int>(folderLen));
        const QString command = QString::fromUtf8(
            reinterpret_cast<const char *>(payload + fixed + folderLen + 2),
            static_cast<int>(commandLen));
        const QString title = QString::fromUtf8(
            reinterpret_cast<const char *>(payload + titleAt + 2), static_cast<int>(titleLen));
        const QString requester = requesterLen ? checkedTabAt(payload + titleAt + 2 + titleLen) : QString();
        emit tabOpenRequested(requestId, originSessionId, folder, command, title, requester);
        break;
    }

    case MSG_PANE_OPEN_REQ: {
        // [4B request_id][36B pane][1B direction][2B cwd_len][cwd][2B cmd_len][cmd]
        // [2B name_len][name], then [36B tab_id] from a daemon that granted
        // CAP2_APP_TAB_CHECK: the tab it judged the split in; and after it
        // [36B requester] from one that granted CAP2_ORCHESTRATOR: the tab whose
        // helper asked.
        // Only a daemon that granted CAP2_PANES forwards one; from any other it
        // is not this message.
        if (!(_capabilities2 & CAP2_PANES)) break;
        const quint32 checkedLen = (_capabilities2 & CAP2_APP_TAB_CHECK) ? SESSION_ID_LEN : 0;
        const quint32 requesterLen = (_capabilities2 & CAP2_ORCHESTRATOR) ? SESSION_ID_LEN : 0;
        const quint32 fixed = 4 + SESSION_ID_LEN + 1 + 2;
        if (len < fixed) {
            qWarning() << "DaemonClient: PANE_OPEN_REQ payload has invalid size";
            break;
        }
        const quint32 requestId = read_u32_le(payload);
        const QString paneSessionId = QString::fromLatin1(
            reinterpret_cast<const char *>(payload + 4), static_cast<int>(SESSION_ID_LEN));
        const quint8 direction = payload[4 + SESSION_ID_LEN];
        const quint32 folderLen = read_u16_le(payload + fixed - 2);
        if (len < fixed + folderLen + 2) {
            qWarning() << "DaemonClient: PANE_OPEN_REQ folder runs past the payload";
            break;
        }
        const quint32 commandLen = read_u16_le(payload + fixed + folderLen);
        const quint32 nameAt = fixed + folderLen + 2 + commandLen;
        if (len < nameAt + 2) {
            qWarning() << "DaemonClient: PANE_OPEN_REQ command runs past the payload";
            break;
        }
        const quint32 nameLen = read_u16_le(payload + nameAt);
        if (len != nameAt + 2 + nameLen + checkedLen + requesterLen) {
            qWarning() << "DaemonClient: PANE_OPEN_REQ fields do not fill the payload";
            break;
        }
        const QString folder = QString::fromUtf8(
            reinterpret_cast<const char *>(payload + fixed), static_cast<int>(folderLen));
        const QString command = QString::fromUtf8(
            reinterpret_cast<const char *>(payload + fixed + folderLen + 2),
            static_cast<int>(commandLen));
        const QString name = QString::fromUtf8(
            reinterpret_cast<const char *>(payload + nameAt + 2), static_cast<int>(nameLen));
        const QString expectedTabId = checkedLen ? checkedTabAt(payload + nameAt + 2 + nameLen) : QString();
        const QString requester = requesterLen ? checkedTabAt(payload + nameAt + 2 + nameLen + checkedLen)
                                               : QString();
        emit paneOpenRequested(requestId, paneSessionId, direction, folder, command, name, expectedTabId, requester);
        break;
    }

    case MSG_PANE_ARRANGE_REQ: {
        // [4B request_id][1B op][36B pane][36B other_pane][36B tab_id]
        // Only a daemon that granted CAP2_PANE_ARRANGE forwards one; from any
        // other it is not this message.
        if (!(_capabilities2 & CAP2_PANE_ARRANGE)) break;
        if (len != PANE_ARRANGE_APP_LEN) {
            qWarning() << "DaemonClient: PANE_ARRANGE_REQ payload has invalid size";
            break;
        }
        const quint32 requestId = read_u32_le(payload);
        const quint8 op = payload[4];
        const QString paneSessionId = QString::fromLatin1(
            reinterpret_cast<const char *>(payload + 5), static_cast<int>(SESSION_ID_LEN));
        const uint8_t *other = payload + 5 + SESSION_ID_LEN;
        QString otherSessionId;
        quint8 percent = 0, axis = 0;
        if (op == PANE_ARRANGE_SIZE) {
            // [1B percent][1B axis][34 NULs] in the other pane's place, only from a
            // daemon that granted CAP2_PANE_SIZE. From any other, or laid out
            // otherwise, the percent stays 0, which is no size: the app refuses it.
            static const uint8_t nuls[SESSION_ID_LEN - 2] = {};
            if ((_capabilities2 & CAP2_PANE_SIZE) && memcmp(other + 2, nuls, sizeof(nuls)) == 0) {
                percent = other[0];
                axis = other[1];
            }
        } else {
            otherSessionId = checkedTabAt(other);
        }
        const QString expectedTabId = checkedTabAt(payload + 5 + 2 * SESSION_ID_LEN);
        emit paneArrangeRequested(requestId, op, paneSessionId, otherSessionId, expectedTabId, percent, axis);
        break;
    }

    case MSG_TAB_ACTION_REQ: {
        // [4B request_id][36B requester][36B target][36B tab_id][1B facts][1B action]
        // [4B timeout_ms][2B count][count x 36B pane][4B args_len][args]
        // Only a daemon that granted CAP2_TAB_ACTION forwards one. One whose
        // lengths do not add up is dropped, as nothing in it can be trusted to
        // answer; one whose fields do not hold is answered TAB_ACTION_REFUSED
        // rather than left to time out. The action is passed on unchecked: QML
        // refuses one it does not know.
        if (!(_capabilities2 & CAP2_TAB_ACTION)) break;
        constexpr uint32_t kFacts = 4 + 3 * SESSION_ID_LEN, kCount = kFacts + 1 + 1 + 4;
        if (len < kCount + 2) {
            qWarning() << "DaemonClient: TAB_ACTION_REQ payload has invalid size";
            break;
        }
        const uint32_t count = read_u16_le(payload + kCount);
        const uint32_t argsAt = kCount + 2 + count * SESSION_ID_LEN + 4;
        if (len < argsAt || len - argsAt != read_u32_le(payload + argsAt - 4)) {
            qWarning() << "DaemonClient: TAB_ACTION_REQ payload has invalid size";
            break;
        }
        const quint32 requestId = read_u32_le(payload);
        if (requestId == 0) {
            qWarning() << "DaemonClient: TAB_ACTION_REQ request is malformed";
            break;
        }
        const auto idAt = [&](uint32_t at) {
            return QString::fromLatin1(reinterpret_cast<const char *>(payload + at), static_cast<int>(SESSION_ID_LEN));
        };
        const QString requester = checkedTabAt(payload + 4);
        const QString target = idAt(4 + SESSION_ID_LEN);
        const QString tabId = idAt(4 + 2 * SESSION_ID_LEN);
        const quint8 facts = payload[kFacts];
        const quint8 action = payload[kFacts + 1];
        const uint32_t timeoutMs = read_u32_le(payload + kFacts + 2);
        QStringList paneIds;
        bool panesOk = true;
        for (uint32_t i = 0; i < count; ++i) {
            paneIds.append(idAt(kCount + 2 + i * SESSION_ID_LEN));
            panesOk = panesOk && isLowercaseUuid(paneIds.last());
        }
        const uint32_t argsLen = len - argsAt;
        _rememberTabActionRequest(requestId, std::min(timeoutMs, TAB_ACTION_MAX_TIMEOUT_MS));
        QString error;
        QVariantMap args;
        if (!requester.isEmpty() && !isLowercaseUuid(requester)) {
            error = QStringLiteral("the request names no session it came from");
        } else if (!isLowercaseUuid(target) || !isLowercaseUuid(tabId) || !panesOk) {
            error = QStringLiteral("the request names no pane and tab");
        } else if (timeoutMs < 1 || timeoutMs > TAB_ACTION_MAX_TIMEOUT_MS) {
            error = QStringLiteral("timeout_ms is not 1 to %1").arg(TAB_ACTION_MAX_TIMEOUT_MS);
        } else if (argsLen > TAB_ACTION_MAX_ARGS) {
            error = QStringLiteral("args are over %1 bytes").arg(TAB_ACTION_MAX_ARGS);
        } else {
            QJsonParseError parsed;
            const QJsonDocument doc = QJsonDocument::fromJson(
                QByteArray::fromRawData(reinterpret_cast<const char *>(payload + argsAt), static_cast<int>(argsLen)),
                &parsed);
            if (parsed.error != QJsonParseError::NoError || !doc.isObject())
                error = QStringLiteral("args are not a JSON object");
            else
                args = doc.object().toVariantMap();
        }
        if (!error.isEmpty()) {
            qWarning() << "DaemonClient: TAB_ACTION_REQ request is malformed:" << error;
            sendTabActionResponse(requestId, TAB_ACTION_REFUSED, QVariantMap{{QStringLiteral("error"), error}});
            break;
        }
        emit tabActionRequested(requestId, requester, target, tabId, facts, paneIds, action,
                                static_cast<int>(timeoutMs), args);
        break;
    }

    case MSG_PROFILE_REQ: {
        // [4B request_id][1B op][1B scope][36B tab_id][36B pane]
        // [2B count][count x 36B session id][2B len][name][2B len][other][2B len][settings]
        // The three fields come once, after the session ids.
        // Only a daemon that granted CAP2_PROFILES forwards one; from any other it
        // is not this message. One whose lengths do not add up is dropped.
        if (!(_capabilities2 & CAP2_PROFILES)) break;
        const uint32_t panesAt = 4 + 1 + 1 + 2 * SESSION_ID_LEN + 2;
        const uint32_t count = len >= panesAt ? read_u16_le(payload + panesAt - 2) : 0;
        uint32_t at = panesAt + count * SESSION_ID_LEN;
        bool ok = len >= panesAt && count <= PROFILE_PANES_MAX;
        QByteArray fields[3];   // name, other, settings
        for (QByteArray &field : fields) {
            if (!ok || at + 2 > len) {
                ok = false;
                break;
            }
            const uint16_t fieldLen = read_u16_le(payload + at);
            if (at + 2 + fieldLen > len) {
                ok = false;
                break;
            }
            field = QByteArray(reinterpret_cast<const char *>(payload + at + 2), fieldLen);
            at += 2 + fieldLen;
        }
        if (!ok || at != len) {
            qWarning() << "DaemonClient: PROFILE_REQ payload has invalid size";
            break;
        }
        QStringList paneIds;
        for (uint32_t i = 0; i < count; ++i)
            paneIds << QString::fromLatin1(reinterpret_cast<const char *>(payload + panesAt + i * SESSION_ID_LEN),
                                           static_cast<int>(SESSION_ID_LEN));
        emit profileRequested(read_u32_le(payload), payload[4], payload[5], checkedTabAt(payload + 6),
                              checkedTabAt(payload + 6 + SESSION_ID_LEN), paneIds, fields[0], fields[1], fields[2]);
        break;
    }

    case MSG_BROWSER_REQ: {
        // [4B request_id][36B requester][36B browser_id][1B action]
        // [4B timeout_ms][4B args_len][args]
        // Only a daemon that granted CAP2_BROWSER forwards one; from any other
        // it is not this message. One whose lengths do not add up is dropped,
        // as nothing in it can be trusted to answer; one whose fields do not
        // hold is answered BROWSER_REFUSED rather than left to time out. The
        // action is passed on unchecked: QML refuses one it does not know.
        if (!(_capabilities2 & CAP2_BROWSER)) break;
        const uint32_t fixed = 4 + 2 * SESSION_ID_LEN + 1 + 4 + 4;
        if (len < fixed || len - fixed != read_u32_le(payload + fixed - 4)) {
            qWarning() << "DaemonClient: BROWSER_REQ payload has invalid size";
            break;
        }
        const quint32 requestId = read_u32_le(payload);
        if (requestId == 0) {
            qWarning() << "DaemonClient: BROWSER_REQ request is malformed";
            break;
        }
        const QString requester = QString::fromLatin1(reinterpret_cast<const char *>(payload + 4),
                                                      static_cast<int>(SESSION_ID_LEN));
        const QString browserId = checkedTabAt(payload + 4 + SESSION_ID_LEN);
        const quint8 action = payload[4 + 2 * SESSION_ID_LEN];
        const uint32_t timeoutMs = read_u32_le(payload + 4 + 2 * SESSION_ID_LEN + 1);
        const uint32_t argsLen = len - fixed;
        _rememberBrowserRequest(requestId, std::min(timeoutMs, BROWSER_MAX_TIMEOUT_MS));
        QString error;
        QVariantMap args;
        if (!isLowercaseUuid(requester)) {
            error = QStringLiteral("the request names no session it came from");
        } else if (!browserId.isEmpty() && !isLowercaseUuid(browserId)) {
            error = QStringLiteral("browser_id is not a browser pane's id");
        } else if (timeoutMs < 1 || timeoutMs > BROWSER_MAX_TIMEOUT_MS) {
            error = QStringLiteral("timeout_ms is not 1 to %1").arg(BROWSER_MAX_TIMEOUT_MS);
        } else if (argsLen > BROWSER_MAX_ARGS) {
            error = QStringLiteral("args are over %1 bytes").arg(BROWSER_MAX_ARGS);
        } else {
            QJsonParseError parsed;
            const QJsonDocument doc = QJsonDocument::fromJson(
                QByteArray::fromRawData(reinterpret_cast<const char *>(payload + fixed), static_cast<int>(argsLen)),
                &parsed);
            if (parsed.error != QJsonParseError::NoError || !doc.isObject())
                error = QStringLiteral("args are not a JSON object");
            else
                args = doc.object().toVariantMap();
        }
        if (!error.isEmpty()) {
            qWarning() << "DaemonClient: BROWSER_REQ request is malformed:" << error;
            sendBrowserResponse(requestId, BROWSER_REFUSED, QVariantMap{{QStringLiteral("error"), error}});
            break;
        }
        emit browserRequested(requestId, requester, browserId, action, static_cast<int>(timeoutMs), args);
        break;
    }

    case MSG_TAB_READ_REQ:
    case MSG_TAB_READ_ACK_REQ: {
        // [4B request_id][36B session_id][2B history_lines]
        if (len != 4 + SESSION_ID_LEN + 2) {
            qWarning() << "DaemonClient: TAB_READ_REQ payload has invalid size";
            break;
        }
        const quint32 requestId = read_u32_le(payload);
        const QByteArray uuid(reinterpret_cast<const char *>(payload + 4),
                              static_cast<int>(SESSION_ID_LEN));
        const int historyLines = read_u16_le(payload + 4 + SESSION_ID_LEN);
        // A session no terminal of ours shows has nobody below to answer for it;
        // saying so now beats letting the caller wait out the deadline.
        if (!_sessions.contains(uuid)) {
            sendTabReadResponse(requestId, TAB_READ_NOT_SHOWN, 0, 0, 0, QByteArray());
            break;
        }
        emit tabReadRequested(requestId, QString::fromLatin1(uuid), historyLines,
                              type == MSG_TAB_READ_ACK_REQ);
        break;
    }

    case MSG_TAB_HANDOVER_ASK: {
        // [4B ask_id][4B seconds_left][36B asker][36B target]
        // [2B len][asker title][2B len][asker AI][2B len][target title]
        // [2B len][target command][2B len][target folder][2B len][reason]
        // What the person is asked to allow is shown whole or not at all: every
        // text must fit the payload and its bound, and nothing may follow.
        const uint32_t fixed = 4 + 4 + 2 * SESSION_ID_LEN;
        if (len < fixed) {
            qWarning() << "DaemonClient: TAB_HANDOVER_ASK payload too short";
            break;
        }
        static const struct { const char *key; size_t max; } kTexts[] = {
            { "askerTitle",    TAB_OPEN_MAX_TITLE },
            { "askerAi",       TAB_HANDOVER_TEXT_MAX },
            { "targetTitle",   TAB_OPEN_MAX_TITLE },
            { "targetCommand", TAB_HANDOVER_TEXT_MAX },
            { "targetFolder",  TAB_OPEN_MAX_FOLDER },
            { "reason",        TAB_HANDOVER_REASON_MAX },
        };
        QVariantMap ask;
        size_t pos = fixed;
        bool whole = true;
        for (const auto &text : kTexts) {
            const char *str; uint16_t slen; size_t consumed;
            if (!read_string(payload + pos, len - pos, &str, &slen, &consumed) || slen > text.max) {
                whole = false;
                break;
            }
            ask.insert(QString::fromLatin1(text.key), QString::fromUtf8(str, slen));
            pos += consumed;
        }
        if (!whole || pos != len) {
            qWarning() << "DaemonClient: TAB_HANDOVER_ASK texts do not fit the payload";
            break;
        }
        const quint32 askId = read_u32_le(payload);
        ask.insert(QStringLiteral("askId"), askId);
        ask.insert(QStringLiteral("secondsLeft"), read_u32_le(payload + 4));
        ask.insert(QStringLiteral("askerSession"), QString::fromLatin1(
            reinterpret_cast<const char *>(payload + 8), static_cast<int>(SESSION_ID_LEN)));
        ask.insert(QStringLiteral("targetSession"), QString::fromLatin1(
            reinterpret_cast<const char *>(payload + 8 + SESSION_ID_LEN), static_cast<int>(SESSION_ID_LEN)));
        _handoverAsks.insert(askId);
        emit tabHandoverAsked(ask);
        break;
    }

    case MSG_TAB_HANDOVER_GROUP: {
        // [4B group_id][1B count][count x 4B ask_id]
        if (len < 5 || payload[4] < 2 || payload[4] > TAB_HANDOVER_GROUP_MAX || len != 5u + 4u * payload[4]) {
            qWarning() << "DaemonClient: TAB_HANDOVER_GROUP payload has invalid size";
            break;
        }
        QVariantList askIds;
        for (uint8_t i = 0; i < payload[4]; ++i)
            askIds.append(read_u32_le(payload + 5 + 4 * i));
        emit tabHandoverGrouped(read_u32_le(payload), askIds);
        break;
    }

    case MSG_TAB_TURN: {
        // [36B session_id][1B busy], from a daemon that granted CAP2_APP_NOTICE only.
        if (!(_capabilities2 & CAP2_APP_NOTICE)) break;
        if (len != TAB_TURN_LEN || payload[SESSION_ID_LEN] > 1) {
            qWarning() << "DaemonClient: TAB_TURN payload is malformed";
            break;
        }
        emit sessionTurn(QString::fromLatin1(reinterpret_cast<const char *>(payload),
                                             static_cast<int>(SESSION_ID_LEN)),
                         payload[SESSION_ID_LEN] == 1);
        break;
    }

    case MSG_TAB_COMPACT: {
        // [36B session_id][8B unix_ms][1B flags][8B before][8B after], from a
        // daemon that granted CAP2_ORCHESTRATOR only. The numbers are the
        // transcript's, as a helper read them: any is shown, none acted on.
        if (!(_capabilities2 & CAP2_ORCHESTRATOR)) break;
        if (len != TAB_COMPACT_LEN) {
            qWarning() << "DaemonClient: TAB_COMPACT payload is malformed";
            break;
        }
        const uint8_t flags = payload[TAB_COMPACT_AT_FLAGS];
        emit sessionCompacted(QString::fromLatin1(reinterpret_cast<const char *>(payload),
                                                  static_cast<int>(SESSION_ID_LEN)),
                              static_cast<double>(read_u64_le(payload + TAB_COMPACT_AT_MS)),
                              (flags & TAB_COMPACT_AUTO) != 0, (flags & TAB_COMPACT_REMINDED) != 0,
                              static_cast<double>(read_u64_le(payload + TAB_COMPACT_AT_BEFORE)),
                              static_cast<double>(read_u64_le(payload + TAB_COMPACT_AT_AFTER)));
        break;
    }

    case MSG_TAB_LINK: {
        // [36B from][36B to][1B kind][8B unix_ms], from a daemon that granted
        // CAP2_TAB_LINK only. A kind this app does not know is a later daemon's:
        // passed over, as the protocol asks.
        if (!(_capabilities2 & CAP2_TAB_LINK)) break;
        if (len != TAB_LINK_LEN) {
            qWarning() << "DaemonClient: TAB_LINK payload is malformed";
            break;
        }
        const uint8_t kind = payload[SESSION_ID_LEN * 2];
        if (kind == 0 || kind > TAB_LINK_KIND_LAST) break;
        emit tabLinked(QString::fromLatin1(reinterpret_cast<const char *>(payload), static_cast<int>(SESSION_ID_LEN)),
                       QString::fromLatin1(reinterpret_cast<const char *>(payload + SESSION_ID_LEN),
                                           static_cast<int>(SESSION_ID_LEN)),
                       kind, static_cast<qint64>(read_u64_le(payload + SESSION_ID_LEN * 2 + 1)));
        break;
    }

    case MSG_PROMPT_SOURCE: {
        // [36B session_id][1B op][2B count], then each prompt
        // [4B seq][8B unix_ms][1B flags][1B name_len][name][2B text_len][text],
        // from a daemon that granted CAP2_PROMPT_SOURCE only; seq and unix_ms
        // are skipped, as nothing here goes by them. All of it is checked
        // before any of it is taken: a list cut short is not the list.
        if (!(_capabilities2 & CAP2_PROMPT_SOURCE)) break;
        const uint8_t op = len >= PROMPT_SOURCE_FIXED ? payload[SESSION_ID_LEN] : 0;
        const uint16_t count = len >= PROMPT_SOURCE_FIXED ? read_u16_le(payload + SESSION_ID_LEN + 1) : 0;
        bool good = (op == PROMPT_SOURCE_LIST || (op == PROMPT_SOURCE_ADD && count == 1)) &&
                    count <= PROMPT_SOURCE_MAX;
        QVector<PromptSource> sources;
        uint32_t at = PROMPT_SOURCE_FIXED;
        for (uint16_t i = 0; good && i < count; ++i) {
            const uint8_t *entry = payload + at;
            good = len - at >= PROMPT_SOURCE_ENTRY_FIXED && !(entry[12] & ~PROMPT_SOURCE_FLAGS_ALL) &&
                   entry[13] <= PROMPT_SOURCE_NAME_MAX && len - at >= PROMPT_SOURCE_ENTRY_FIXED + entry[13];
            if (!good) break;
            const uint8_t nameLen = entry[13];
            const uint16_t textLen = read_u16_le(entry + 14 + nameLen);
            good = textLen <= PROMPT_SOURCE_TEXT_MAX && len - at >= PROMPT_SOURCE_ENTRY_FIXED + nameLen + textLen;
            if (!good) break;
            PromptSource source;
            source.fromDevice = (entry[12] & PROMPT_FROM_DEVICE) != 0;
            source.whole = (entry[12] & PROMPT_TEXT_WHOLE) != 0;
            if (source.fromDevice) {
                // Shown as plain text, on one line: no control character stays in it.
                QString name = QString::fromUtf8(reinterpret_cast<const char *>(entry + 14), nameLen);
                for (QChar &c : name)
                    if (c.category() == QChar::Other_Control || c == QChar::LineSeparator ||
                        c == QChar::ParagraphSeparator)
                        c = QLatin1Char(' ');
                source.deviceName = name.trimmed();
            }
            source.text = QString::fromUtf8(reinterpret_cast<const char *>(entry + 16 + nameLen), textLen);
            sources.append(source);
            at += PROMPT_SOURCE_ENTRY_FIXED + nameLen + textLen;
        }
        if (!good || at != len) {
            qWarning() << "DaemonClient: PROMPT_SOURCE payload is malformed";
            break;
        }
        if (PersistentPty *pty = _findSession(payload, len))
            pty->handlePromptSources(op == PROMPT_SOURCE_LIST, sources);
        break;
    }

    case MSG_TAB_HANDOVER_ANSWER: {
        // A remote client's answer to an ask of the app's own, for one told to
        // this connection's daemon and not over: [4B ask_id][1B allow: 0 or 1]
        if (len != 4 + 1 || payload[4] > 1) {
            qWarning() << "DaemonClient: TAB_HANDOVER_ANSWER payload is malformed";
            break;
        }
        const quint32 askId = read_u32_le(payload);
        if (_paneAsks.contains(askId))
            emit paneAskAnswered(askId, payload[4] == 1);
        break;
    }

    case MSG_TAB_HANDOVER_DONE: {
        // [4B ask_id][1B TabHandoverOutcome]
        if (len != 4 + 1) {
            qWarning() << "DaemonClient: TAB_HANDOVER_DONE payload has invalid size";
            break;
        }
        const quint32 askId = read_u32_le(payload);
        _handoverAsks.remove(askId);
        emit tabHandoverDone(askId, payload[4]);
        break;
    }

    case MSG_TAB_HANDOVER_STATE: {
        // [2B count] count x { [36B target][36B owner][2B len][owner title] },
        // each with [1B flags] last from a daemon that granted CAP2_ORCHESTRATOR.
        // All or nothing: a list cut short would show a handed-over tab as the
        // person's own.
        const size_t flagsLen = (_capabilities2 & CAP2_ORCHESTRATOR) ? 1 : 0;
        if (len < 2) {
            qWarning() << "DaemonClient: TAB_HANDOVER_STATE payload too short";
            break;
        }
        const uint16_t count = read_u16_le(payload);
        size_t pos = 2;
        QVariantList rows;
        QSet<QByteArray> targets;
        bool whole = true;
        for (uint16_t i = 0; i < count; ++i) {
            const char *str; uint16_t slen; size_t consumed;
            if (len - pos < 2 * SESSION_ID_LEN ||
                !read_string(payload + pos + 2 * SESSION_ID_LEN, len - pos - 2 * SESSION_ID_LEN,
                             &str, &slen, &consumed) ||
                len - pos - 2 * SESSION_ID_LEN - consumed < flagsLen) {
                whole = false;
                break;
            }
            const QByteArray target(reinterpret_cast<const char *>(payload + pos),
                                    static_cast<int>(SESSION_ID_LEN));
            QVariantMap row;
            row.insert(QStringLiteral("target"), QString::fromLatin1(target));
            row.insert(QStringLiteral("owner"), QString::fromLatin1(
                reinterpret_cast<const char *>(payload + pos + SESSION_ID_LEN),
                static_cast<int>(SESSION_ID_LEN)));
            row.insert(QStringLiteral("ownerTitle"), QString::fromUtf8(str, slen));
            pos += 2 * SESSION_ID_LEN + consumed;
            row.insert(QStringLiteral("opened"), flagsLen && (payload[pos] & TAB_HANDOVER_OPENED));
            rows.append(row);
            targets.insert(target);
            pos += flagsLen;
        }
        if (!whole || pos != len) {
            qWarning() << "DaemonClient: TAB_HANDOVER_STATE rows do not fit the payload";
            break;
        }
        _handedOverTabs = targets;
        emit tabHandoverState(rows);
        break;
    }

    case MSG_REQUEST_FINGERPRINT: {
        // [36B session_id] — the daemon asks the owning session to build + send a
        // transcript fingerprint. Routed to the matching KSession by session id.
        if (len < SESSION_ID_LEN) {
            qWarning() << "DaemonClient: REQUEST_FINGERPRINT payload too short";
            break;
        }
        QString sessionId = QString::fromLatin1(
            reinterpret_cast<const char *>(payload), SESSION_ID_LEN);
        emit transcriptFingerprintRequested(sessionId);
        break;
    }

    case MSG_AUTO_ANSWER_POLICY: {
        // [36B session_id][1B enabled] — the daemon pushed a per-session
        // auto-answer policy change (another client toggled it, or the current
        // value delivered on a fresh attach). Routed to the owning KSession by
        // session id, which applies it to the local detector and re-emits to
        // QML. We do NOT echo it back — the daemon is the source of this value.
        if (len < SESSION_ID_LEN + 1) {
            qWarning() << "DaemonClient: AUTO_ANSWER_POLICY payload too short";
            break;
        }
        QString sessionId = QString::fromLatin1(
            reinterpret_cast<const char *>(payload), SESSION_ID_LEN);
        bool enabled = (payload[SESSION_ID_LEN] != 0);
        emit autoAnswerPolicyReceived(sessionId, enabled);
        break;
    }

    case MSG_SESSION_NOTE_STATE: {
        // [36B session_id][1B scope][1B status][4B revision][4B request_id][2B len][text]
        const uint32_t kHeader = SESSION_ID_LEN + 1 + 1 + 4 + 4 + 2;
        if (len < kHeader) {
            qWarning() << "DaemonClient: SESSION_NOTE_STATE payload too short";
            break;
        }
        QString sessionId = QString::fromLatin1(
            reinterpret_cast<const char *>(payload), SESSION_ID_LEN);
        const uint8_t scope  = payload[SESSION_ID_LEN];
        const uint8_t status = payload[SESSION_ID_LEN + 1];
        const quint32 rev    = read_u32_le(payload + SESSION_ID_LEN + 2);
        const quint32 reqId  = read_u32_le(payload + SESSION_ID_LEN + 6);
        const uint16_t tlen  = read_u16_le(payload + SESSION_ID_LEN + 10);
        if (kHeader + tlen != len) {
            qWarning() << "DaemonClient: SESSION_NOTE_STATE length mismatch";
            break;
        }
        QString text = QString::fromUtf8(
            reinterpret_cast<const char *>(payload + kHeader), tlen);
        if (reqId != 0 && scope == NOTE_SCOPE_SESSION) {
            const QString from = _migrationsSent.take({sessionId, reqId});
            if (!from.isEmpty() && status == NOTE_MIGRATED) emit noteMigrated(from, sessionId);
        }
        emit sessionNoteReceived(sessionId, scope, status, rev, text, reqId);
        break;
    }

    case MSG_AUTO_ANSWER_SESSION_PHRASES: {
        // [36B session_id][4B list_version][2B count][per entry: [2B id_len][id]]
        // All-or-nothing: any short read drops the whole frame rather than
        // applying a partial arming, which would silently disarm phrases.
        if (len < SESSION_ID_LEN + 6) {
            qWarning() << "DaemonClient: AUTO_ANSWER_SESSION_PHRASES payload too short";
            break;
        }
        QString sessionId = QString::fromLatin1(
            reinterpret_cast<const char *>(payload), SESSION_ID_LEN);
        const uint8_t *b = payload + SESSION_ID_LEN;
        uint32_t rest = len - SESSION_ID_LEN;
        quint32 listVersion = read_u32_le(b);
        uint16_t count = read_u16_le(b + 4);
        if (count > MAX_AUTO_ANSWER_PHRASES) {
            qWarning() << "DaemonClient: AUTO_ANSWER_SESSION_PHRASES count" << count << "over cap";
            break;
        }
        QStringList ids;
        uint32_t off = 6;
        bool ok = true;
        for (uint16_t k = 0; k < count; ++k) {
            if (off + 2 > rest) { ok = false; break; }
            uint16_t idLen = read_u16_le(b + off);
            off += 2;
            if (off + idLen > rest) { ok = false; break; }
            ids.append(QString::fromUtf8(reinterpret_cast<const char *>(b + off), idLen));
            off += idLen;
        }
        if (!ok) {
            qWarning() << "DaemonClient: AUTO_ANSWER_SESSION_PHRASES truncated entry";
            break;
        }
        emit autoAnswerSessionPhrasesReceived(sessionId, listVersion, ids);
        break;
    }

    case MSG_SIZE_CHANGED: {
        // [36B session_id][2B rows][2B cols][1B remote_flag]
        if (len < SESSION_ID_LEN + 5) break;
        uint16_t rows = read_u16_le(payload + SESSION_ID_LEN);
        uint16_t cols = read_u16_le(payload + SESSION_ID_LEN + 2);
        bool remoteOwns = (payload[SESSION_ID_LEN + 4] != 0);
        PersistentPty *pty = _findSession(payload, len);
        if (pty)
            pty->handleSizeChanged(rows, cols, remoteOwns);
        break;
    }

    case MSG_SESSION_CONTROL_STATUS: {
        // [36B session_id][1B remote_owns][2B device_name_len][device_name UTF-8]
        // [1B remote_watching]  -- optional, absent from older daemons
        if (len < SESSION_ID_LEN + 1) break;
        bool remoteOwns = (payload[SESSION_ID_LEN] != 0);
        // Without the trailing byte, attached has to stand in for watching:
        // it is all an older daemon can say.
        bool remoteWatching = remoteOwns;
        QString deviceName;
        if (len >= SESSION_ID_LEN + 3) {
            uint16_t nameLen = read_u16_le(payload + SESSION_ID_LEN + 1);
            if (SESSION_ID_LEN + 3 + nameLen <= len)
                deviceName = QString::fromUtf8(
                    reinterpret_cast<const char *>(payload + SESSION_ID_LEN + 3),
                    nameLen);
            if (SESSION_ID_LEN + 3 + nameLen + 1 <= len)
                remoteWatching = remoteOwns && payload[SESSION_ID_LEN + 3 + nameLen] != 0;
        }
        PersistentPty *pty = _findSession(payload, len);
        if (pty)
            pty->handleSessionControlStatus(remoteOwns, deviceName, remoteWatching);
        break;
    }

    case MSG_CURSOR_VISIBILITY: {
        // [36B session_id][1B visible]
        // The daemon sends this right after MSG_REPLAY_END to correct the
        // emulator's DECTCEM state in case the replayed ring ended with
        // \e[?25l and no matching \e[?25h.
        if (len < SESSION_ID_LEN + 1) break;
        PersistentPty *pty = _findSession(payload, len);
        if (pty) {
            bool visible = (payload[SESSION_ID_LEN] != 0);
            pty->handleCursorVisibility(visible);
        }
        break;
    }

    case MSG_CURSOR_SETTINGS: {
        // Sent from Mac to daemon as a broadcast to remote clients. The
        // daemon may echo it back in multi-client scenarios — silently
        // ignore here so it doesn't fall through to the "unknown message
        // type" warning.
        break;
    }

    case MSG_REQUEST_SCROLLBACK: {
        // Daemon is asking us for the client-side scrollback for a session
        // because a remote client just attached and the daemon wants to
        // forward the same history Mac has. There are two response shapes,
        // chosen by the daemon's want_rendered hint:
        //
        //   want_rendered=0 (or absent — back-compat): legacy byte stream
        //     MSG_PUSH_SCROLLBACK[36B session_id][has_state]
        //                        [optional 12B state][raw bytes...]
        //
        //   want_rendered=1 (rendered scrollback, CAP_RENDERED_SCROLLBACK on
        //   both ends):
        //     MSG_PUSH_SCROLLBACK[36B session_id][1B kind=PUSH_SCROLLBACK_RENDERED]
        //                        [4B row_count][2B cols][rows...]
        //
        // The kind byte is ONLY present when we reply in rendered form, so
        // the daemon can disambiguate by checking that byte under the
        // CAP_RENDERED_SCROLLBACK gate it tracks itself.
        //
        // Empty / unknown / not-yet-attached sessions: respond anyway with
        // zero rows / zero bytes so the daemon clears its pending entry
        // promptly instead of waiting for the 500ms timeout.
        if (len < SESSION_ID_LEN) {
            qWarning() << "DaemonClient: REQUEST_SCROLLBACK payload too short";
            break;
        }
        QByteArray uuid;
        PersistentPty *pty = _findSession(payload, len, &uuid);

        const bool wantRendered =
            (len > SESSION_ID_LEN) && (payload[SESSION_ID_LEN] != 0) &&
            (_capabilities & CAP_RENDERED_SCROLLBACK);

        if (wantRendered) {
            QByteArray rendered;
            if (pty)
                rendered = pty->captureRenderedScrollback();

            QByteArray payloadBytes;
            payloadBytes.resize(1 + rendered.size());
            payloadBytes[0] = char(PUSH_SCROLLBACK_RENDERED);
            if (!rendered.isEmpty()) {
                memcpy(payloadBytes.data() + 1,
                       rendered.constData(),
                       static_cast<size_t>(rendered.size()));
            }
            _sendSessionBlob(uuid, payloadBytes, MSG_PUSH_SCROLLBACK);

            // Also emit a fresh authoritative SNAPSHOT + active-screen seed
            // through the proper Mac-authoritative pipeline. The legacy
            // response above carries scrollback cells only; the daemon will
            // wrap those in a synthetic prefix for back-compat clients. For
            // CAP_AUTHORITATIVE_SCROLLBACK clients we additionally need the
            // ACTIVE SCREEN content (not in HistoryScroll) so a session
            // whose content fits on one screen isn't blank on the client.
            // requestSnapshotResyncFromRemote() bypasses snapshot-in-flight
            // throttle, calls _emitSnapshotPush(), and on success ships the
            // paired active-screen seed via sendActiveScreenSeed().
            //
            // During initial remote attach the daemon has not necessarily
            // completed remote-size ownership and redraw settling before this
            // request is answered. On the primary screen, rows below the local
            // Mac view can therefore still hold stale cells from a previous
            // remote geometry; the remote client applies the seed before live
            // bytes, and the live stream may not touch those bottom rows. Blank
            // only those Mac-hidden rows for this initial attach seed.
            if (pty)
                pty->requestSnapshotResyncFromRemote(/*blankRemoteOnlyRows=*/true);
            break;
        }

        QByteArray bytes;
        QByteArray state;
        if (pty) {
            bytes = pty->captureScrollback();
            state = pty->captureScrollbackStatePayload();
        }

        const bool hasState = state.size() == 12;
        QByteArray payloadBytes;
        payloadBytes.resize(1 + (hasState ? state.size() : 0) + bytes.size());
        int pos = 0;
        payloadBytes[pos++] = hasState ? char(1) : char(0);
        if (hasState) {
            memcpy(payloadBytes.data() + pos,
                   state.constData(),
                   static_cast<size_t>(state.size()));
            pos += state.size();
        }
        if (!bytes.isEmpty()) {
            memcpy(payloadBytes.data() + pos,
                   bytes.constData(),
                   static_cast<size_t>(bytes.size()));
        }
        _sendSessionBlob(uuid, payloadBytes, MSG_PUSH_SCROLLBACK);
        break;
    }

    case MSG_REQUEST_SNAPSHOT_RESYNC: {
        // Daemon forwarded a resync request from a remote client. The
        // payload is just the session id; locate the matching PersistentPty
        // and ask it to ship a fresh SNAPSHOT push. Bypasses the snapshot-
        // in-flight throttle since this is an explicit catch-up rather
        // than a resize burst.
        if (len < SESSION_ID_LEN) {
            qWarning() << "DaemonClient: REQUEST_SNAPSHOT_RESYNC payload too short";
            break;
        }
        PersistentPty *pty = _findSession(payload, len);
        if (!pty) {
            break;
        }
        pty->requestSnapshotResyncFromRemote(/*blankRemoteOnlyRows=*/true);
        break;
    }

    default:
        qWarning() << "DaemonClient: unknown message type"
                    << Qt::hex << type;
        break;
    }
}

} // namespace Konsole
