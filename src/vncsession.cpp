#include "vncsession.h"

#include <algorithm>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <QtEndian>

#include <rfb/rfbclient.h>

#include "log.h"

namespace {

// rfbClientSetClientData() keys its data by an address.
char sessionTag;

VncSession *sessionOf(rfbClient *client) {
    return static_cast<VncSession *>(rfbClientGetClientData(client, &sessionTag));
}

// libvncclient reports why a connection failed only to its log, so the last
// line it logged on this thread is the reason a failure shows.
thread_local QString lastLog;

void keepLog(const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    lastLog = QString::vasprintf(format, arguments).trimmed();
    va_end(arguments);
}

void dropLog(const char *, ...) {}

} // namespace

VncSession::VncSession(QObject *parent) : Session(parent) {
    m_wake = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    rfbClientErr = keepLog;
    rfbClientLog = dropLog;
}

VncSession::~VncSession() {
    shutdown();
    if (m_wake >= 0)
        ::close(m_wake);
}

void VncSession::wake() {
    const quint64 one = 1;
    if (::write(m_wake, &one, sizeof(one)) < 0) {
        // The counter is full, so run() is already due to wake.
    }
}

bool VncSession::allocate(rfbClient *client) {
    // 32 bits a pixel in the byte order QImage::Format_RGB32 has, so a frame
    // is handed on without converting it.
    qCInfo(lcSession).noquote() << target().logTag << "vnc framebuffer" << client->width << "x" << client->height;
    m_buffer = QImage(client->width, client->height, QImage::Format_RGB32);
    if (m_buffer.isNull())
        return false;
    m_buffer.fill(Qt::black);
    client->frameBuffer = m_buffer.bits();
    return true;
}

char *VncSession::password() {
    QString username, password = target().password;
    // A saved password is tried once; the server asking again means it was wrong.
    if (m_askedForPassword || password.isEmpty()) {
        if (!askCredentials(false, &username, &password)) {
            m_declined = true;
            return nullptr;
        }
    }
    m_askedForPassword = true;
    return strdup(password.toUtf8().constData());
}

void *VncSession::credential(int type) {
    auto *credential = static_cast<rfbCredential *>(calloc(1, sizeof(rfbCredential)));
    // Empty X.509 credentials make libvncclient check the server against the
    // system's certificate authorities.
    if (type != rfbCredentialTypeUser)
        return credential;
    QString username = target().username, password = target().password;
    if (m_askedForPassword || username.isEmpty() || password.isEmpty()) {
        if (!askCredentials(true, &username, &password)) {
            m_declined = true;
            free(credential);
            return nullptr;
        }
    }
    m_askedForPassword = true;
    credential->userCredential.username = strdup(username.toUtf8().constData());
    credential->userCredential.password = strdup(password.toUtf8().constData());
    return credential;
}

void VncSession::send(rfbClient *client, const Input &input) {
    auto clamped = [client](const QPoint &position) {
        return QPoint(qBound(0, position.x(), client->width - 1), qBound(0, position.y(), client->height - 1));
    };
    switch (input.type) {
    case Input::Pointer:
        m_position = clamped(input.position);
        m_buttons = (input.buttons & Qt::LeftButton ? rfbButton1Mask : 0) | (input.buttons & Qt::MiddleButton ? rfbButton2Mask : 0)
                    | (input.buttons & Qt::RightButton ? rfbButton3Mask : 0);
        SendPointerEvent(client, m_position.x(), m_position.y(), m_buttons);
        break;
    case Input::Wheel: {
        // VNC scrolls by clicking buttons 4 to 7, one click a notch; a
        // touchpad's smaller steps add up to notches.
        m_position = clamped(input.position);
        m_wheelRest += input.delta;
        auto click = [&](int &rest, int forward, int backward) {
            for (; rest >= 120; rest -= 120) {
                SendPointerEvent(client, m_position.x(), m_position.y(), m_buttons | forward);
                SendPointerEvent(client, m_position.x(), m_position.y(), m_buttons);
            }
            for (; rest <= -120; rest += 120) {
                SendPointerEvent(client, m_position.x(), m_position.y(), m_buttons | backward);
                SendPointerEvent(client, m_position.x(), m_position.y(), m_buttons);
            }
        };
        click(m_wheelRest.ry(), rfbButton4Mask, rfbButton5Mask);
        click(m_wheelRest.rx(), 1 << 5, 1 << 6);
        break;
    }
    case Input::Key:
        if (input.keysym)
            SendKeyEvent(client, input.keysym, input.down);
        break;
    case Input::Viewport:
        break;
    case Input::Clipboard:
        m_clipboardText = input.text;
        sendClipboard(client);
        break;
    }
}

void VncSession::sendClipboard(rfbClient *client) {
    // UTF-8 where the server takes the extended clipboard; otherwise
    // Latin-1, which can't carry the rest, so such text stays here.
    if (client->extendedClipboardServerCapabilities) {
        QByteArray text = QString(m_clipboardText).replace("\r\n", "\n").replace('\n', "\r\n").toUtf8();
        SendClientCutTextUTF8(client, text.data(), int(text.size()));
    } else if (std::all_of(m_clipboardText.cbegin(), m_clipboardText.cend(), [](QChar c) { return c.unicode() <= 0xff; })) {
        QByteArray text = m_clipboardText.toLatin1();
        SendClientCutText(client, text.data(), int(text.size()));
    }
}

void VncSession::answerClipboardCaps(rfbClient *client) {
    // A server with the extended clipboard sends a client that never says
    // what it takes only a notice that text is there, which libvncclient
    // drops (or, from LibVNCServer, nothing). Saying it takes the text itself,
    // up to the 1 MiB libvncclient reads, has the text sent along.
    if (m_clipboardCapsSent || !client->extendedClipboardServerCapabilities)
        return;
    m_clipboardCapsSent = true;
    char caps[sz_rfbClientCutTextMsg + 8] = {rfbClientCutText};
    qToBigEndian<qint32>(-8, caps + 4);
    qToBigEndian<quint32>(rfbExtendedClipboard_Caps | rfbExtendedClipboard_Provide | rfbExtendedClipboard_Text, caps + 8);
    qToBigEndian<quint32>((1u << 20) - 1, caps + 12);
    WriteToRFBServer(client, caps, sizeof(caps));
    // What was copied before the server said it has the extended clipboard
    // went as Latin-1, or not at all.
    if (!m_clipboardText.isEmpty())
        sendClipboard(client);
}

void VncSession::run() {
    rfbClient *client = rfbGetClient(8, 3, 4);
    client->format.redShift = 16;
    client->format.greenShift = 8;
    client->format.blueShift = 0;
    client->canHandleNewFBSize = TRUE;
    client->connectTimeout = 10;
    client->serverHost = strdup(target().host.toUtf8().constData());
    client->serverPort = target().port;
    rfbClientSetClientData(client, &sessionTag, this);
    client->MallocFrameBuffer = [](rfbClient *c) -> rfbBool { return sessionOf(c)->allocate(c); };
    client->GetPassword = [](rfbClient *c) { return sessionOf(c)->password(); };
    client->GetCredential = [](rfbClient *c, int type) {
        return static_cast<rfbCredential *>(sessionOf(c)->credential(type));
    };
    client->FinishedFrameBufferUpdate = [](rfbClient *c) {
        VncSession *session = sessionOf(c);
        const QImage &buffer = session->m_buffer;
        session->publish(opaqueCopy(buffer.constBits(), buffer.width(), buffer.height(), buffer.bytesPerLine()));
    };
    client->GotXCutText = [](rfbClient *c, const char *text, int length) {
        VncSession *session = sessionOf(c);
        session->remoteClipboard(QString::fromLatin1(text, length), session->localCopies());
    };
    // Setting this has libvncclient ask for the extended clipboard.
    client->GotXCutTextUTF8 = [](rfbClient *c, const char *text, int length) {
        VncSession *session = sessionOf(c);
        session->remoteClipboard(QString::fromUtf8(text, qstrnlen(text, uint(length))).replace("\r\n", "\n"),
                                 session->localCopies());
    };

    lastLog.clear();
    // On failure this frees the client itself.
    if (!rfbInitClient(client, nullptr, nullptr)) {
        if (m_declined || stopping())
            return;
        if (m_askedForPassword)
            fail(tr("The server turned the password down."), true);
        // Before the server has said anything, libvncclient's log names only
        // the function of its own that failed.
        else if (lastLog.isEmpty() || lastLog.startsWith("Connect") || lastLog.startsWith("Unable to connect"))
            fail(tr("Nothing answers at %1, port %2.").arg(target().host).arg(target().port));
        else
            fail(lastLog);
        return;
    }
    connected();

    while (!stopping()) {
        const QList<Input> inputs = takeInputs();
        for (const Input &input : inputs)
            send(client, input);
        // What libvncclient has read ahead never shows up in poll().
        if (client->buffered == 0) {
            pollfd waits[2] = {{client->sock, POLLIN, 0}, {m_wake, POLLIN, 0}};
            if (poll(waits, 2, -1) < 0)
                continue;
            if (waits[1].revents) {
                quint64 count;
                if (::read(m_wake, &count, sizeof(count)) < 0) {
                    // Already drained.
                }
            }
            if (!waits[0].revents)
                continue;
        }
        if (!HandleRFBServerMessage(client)) {
            qCInfo(lcSession).noquote() << target().logTag << "vnc connection lost, libvncclient said:" << lastLog;
            fail(tr("The connection was lost."));
            break;
        }
        answerClipboardCaps(client);
    }
    // The buffer is the session's, not libvncclient's to free.
    client->frameBuffer = nullptr;
    rfbClientCleanup(client);
}
