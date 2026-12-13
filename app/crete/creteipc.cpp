#include "creteipc.h"
#include "settings/streamingpreferences.h"

#include "cli/startstream.h"
#include "streaming/session.h"
#include "SDL_compat.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLocalSocket>
#include <QMutex>
#include <QMutexLocker>
#include <QThread>

#ifdef Q_OS_WIN32
#include <SDL_syswm.h>
#include <Windows.h>
#include <dwmapi.h>
#include <shellapi.h>
#pragma comment(lib, "shell32.lib")
#endif

CreteIpc* CreteIpc::s_Instance = nullptr;

namespace {
// Protects the first error (written from the connection thread, read at exit).
QMutex s_ErrorLock;
// Version of the message format; CreteOS checks it in "hello".
constexpr int kProtocol = 1;
}

void CreteIpc::startFromArguments(const QStringList& args)
{
    int index = args.indexOf("--crete-ipc");
    if (index < 0 || index + 1 >= args.size()) {
        return;
    }

    QString pipeName = args.at(index + 1);
    if (pipeName.isEmpty() || pipeName.startsWith('-')) {
        return;
    }

    auto ipc = new CreteIpc(pipeName);
    auto value = [&args](const char* name) {
        int at = args.indexOf(name);
        return at >= 0 && at + 1 < args.size() ? args.at(at + 1) : QString();
    };
    ipc->m_Title = value("--crete-title").left(120);
    ipc->m_IconPath = value("--crete-icon");
    ipc->m_Thread->start();

    // Connect before the launcher runs so CreteOS hears every stage. If CreteOS is not
    // listening (it gave up, or was closed), behave as ordinary Moonlight: the player must
    // never be left with a hidden client.
    QMetaObject::invokeMethod(ipc, "connectPipe", Qt::BlockingQueuedConnection);
    if (ipc->m_Socket == nullptr || ipc->m_Socket->state() != QLocalSocket::ConnectedState) {
        qWarning() << "CreteOS channel" << pipeName << "is not available; running as ordinary Moonlight";
        ipc->m_Thread->quit();
        ipc->m_Thread->wait();
        return;
    }

    s_Instance = ipc;
    qInfo() << "CreteOS mode: connected to" << pipeName;

    QJsonObject hello;
    hello["type"] = "hello";
    hello["protocol"] = kProtocol;
    hello["pid"] = (qint64)QCoreApplication::applicationPid();
    hello["version"] = QCoreApplication::applicationVersion();
    hello["settings"] = ipc->settingsSnapshot()["settings"];
    ipc->send(hello);
}

CreteIpc::CreteIpc(const QString& pipeName)
    : m_PipeName(pipeName),
      m_Thread(new QThread()),
      m_Socket(nullptr),
      m_WindowHandle(nullptr),
      m_FirstFrameSent(false),
      m_StatsOverlay(false),
      m_Muted(false),
      m_LiveInput(0),
      m_LiveInputKnown(false),
      m_ReconnectPending(false),
      m_Cancelled(false),
      m_Disconnected(false),
      m_Ended(false),
      m_SessionStarted(false)
{
    // The stream takes over the main thread (Session::exec runs SDL's loop there and Qt's
    // loop stops), so the channel has a thread and event loop of its own.
    m_Thread->setObjectName("CreteOS IPC");
    moveToThread(m_Thread);
}

void CreteIpc::connectPipe()
{
    m_Socket = new QLocalSocket(this);
    connect(m_Socket, &QLocalSocket::readyRead, this, &CreteIpc::onReadyRead);
    connect(m_Socket, &QLocalSocket::disconnected, this, [] {
        // CreteOS went away. Keep the stream: the player may still be playing.
        qWarning() << "CreteOS channel closed";
    });
    m_Socket->connectToServer(m_PipeName);
    m_Socket->waitForConnected(3000);
}

void CreteIpc::writeLine(const QByteArray& line)
{
    if (m_Socket != nullptr && m_Socket->state() == QLocalSocket::ConnectedState) {
        m_Socket->write(line);
        m_Socket->flush();
    }
}

void CreteIpc::flush()
{
    if (m_Socket != nullptr && m_Socket->state() == QLocalSocket::ConnectedState) {
        m_Socket->waitForBytesWritten(1000);
    }
}

void CreteIpc::send(const QJsonObject& message)
{
    QByteArray line = QJsonDocument(message).toJson(QJsonDocument::Compact);
    line.append('\n');
    QMetaObject::invokeMethod(this, "writeLine", Qt::QueuedConnection, Q_ARG(QByteArray, line));
}

void CreteIpc::stage(const QString& name)
{
    QJsonObject message;
    message["type"] = "stage";
    message["name"] = name;
    send(message);
}

void CreteIpc::error(const QString& text)
{
    // Interrupting a connection on CreteOS's cancel fails its current stage: not an error.
    if (m_Cancelled) {
        qInfo() << "CreteOS mode: after cancel:" << text;
        return;
    }

    {
        QMutexLocker locker(&s_ErrorLock);
        if (m_FirstError.isEmpty()) {
            m_FirstError = text;
        }
    }

    QJsonObject message;
    message["type"] = "error";
    message["message"] = text;
    send(message);
}

void CreteIpc::connected()
{
    QJsonObject message;
    message["type"] = "connected";
    send(message);
}

void CreteIpc::attachLauncher(QObject* object)
{
    auto launcher = qobject_cast<CliStartStream::Launcher*>(object);
    if (launcher == nullptr) {
        return;
    }

    // Direct connections: send() is thread-safe and these fire on the main thread.
    connect(launcher, &CliStartStream::Launcher::searchingComputer, this,
            [this] { stage("Finding the PC"); }, Qt::DirectConnection);
    connect(launcher, &CliStartStream::Launcher::searchingApp, this,
            [this] { stage("Loading the app list"); }, Qt::DirectConnection);
    connect(launcher, &CliStartStream::Launcher::failed, this,
            [this](QString text) { error(text); }, Qt::DirectConnection);
    connect(launcher, &CliStartStream::Launcher::appQuitRequired, this,
            [this](QString appName) {
                // Never quit someone's host app silently. CreteOS decides what to do next.
                error(QObject::tr("%1 is already running on the PC.").arg(appName));
            }, Qt::DirectConnection);
    connect(launcher, &CliStartStream::Launcher::sessionCreated, this,
            [this](QString, Session* session) { attachSession(session); }, Qt::DirectConnection);
}

void CreteIpc::attachSession(Session* session)
{
    m_SessionStarted = true;
    connect(session, &Session::stageStarting, this,
            [this](QString name) { stage(name); }, Qt::DirectConnection);
    connect(session, &Session::stageFailed, this,
            [this](QString name, int code, QString ports) {
                QString text = QObject::tr("Starting %1 failed: Error %2").arg(name).arg(code);
                if (!ports.isEmpty()) {
                    text += " " + QObject::tr("(check port(s) %1)").arg(ports);
                }
                error(text);
            }, Qt::DirectConnection);
    connect(session, &Session::displayLaunchError, this,
            [this](QString text) { error(text); }, Qt::DirectConnection);
    connect(session, &Session::connectionStarted, this,
            [this] { connected(); }, Qt::DirectConnection);
    connect(session, &Session::sessionFinished, this,
            [this](int) { sendEnded(QString()); }, Qt::DirectConnection);
}

void CreteIpc::setStreamWindow(SDL_Window* window)
{
#ifdef Q_OS_WIN32
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    if (!SDL_GetWindowWMInfo(window, &info) || info.subsystem != SDL_SYSWM_WINDOWS) {
        return;
    }

    m_WindowHandle = info.info.win.window;
    m_FirstFrameSent = false;

    // CreteOS's icon instead of Moonlight's, for Alt-Tab and the taskbar.
    if (!m_IconPath.isEmpty()) {
        // (Not "small": the Windows headers define it as a macro.)
        HICON iconLarge = nullptr, iconSmall = nullptr;
        std::wstring path = m_IconPath.toStdWString();
        if (ExtractIconExW(path.c_str(), 0, &iconLarge, &iconSmall, 1) > 0) {
            if (iconLarge) SendMessageW((HWND)m_WindowHandle, WM_SETICON, ICON_BIG, (LPARAM)iconLarge);
            if (iconSmall) SendMessageW((HWND)m_WindowHandle, WM_SETICON, ICON_SMALL, (LPARAM)iconSmall);
        }
    }

    // Cloaked windows are still composed by DWM (so presentation and timing are real),
    // but nothing is drawn until we uncloak. Only the owning process may set this.
    BOOL cloak = TRUE;
    HRESULT hr = DwmSetWindowAttribute((HWND)m_WindowHandle, DWMWA_CLOAK, &cloak, sizeof(cloak));
    qInfo() << "CreteOS mode: stream window cloaked until the first frame:" << SUCCEEDED(hr);
#else
    Q_UNUSED(window);
    m_FirstFrameSent = false;
#endif
}

void CreteIpc::frameRendered(int width, int height)
{
    // Every frame calls this; only the first does anything.
    bool expected = false;
    if (!m_FirstFrameSent.compare_exchange_strong(expected, true)) {
        return;
    }

#ifdef Q_OS_WIN32
    if (m_WindowHandle != nullptr) {
        BOOL cloak = FALSE;
        DwmSetWindowAttribute((HWND)m_WindowHandle, DWMWA_CLOAK, &cloak, sizeof(cloak));
    }
#endif

    QJsonObject message;
    message["type"] = "first-frame";
    message["width"] = width;
    message["height"] = height;
    send(message);
}

const char* CreteIpc::liveInputKey(int which)
{
    static const char* keys[] = { "mouseMode", "cursor", "pointerLock", "systemKeys" };
    return which >= 0 && which < 4 ? keys[which] : "";
}

void CreteIpc::paired()
{
    QJsonObject message;
    message["type"] = "paired";
    send(message);
}

void CreteIpc::applyReconnect(StreamingPreferences* preferences)
{
    QJsonObject wanted;
    {
        QMutexLocker locker(&s_ErrorLock);
        wanted = m_Reconnect;
    }
    m_ReconnectPending = false;
    if (preferences == nullptr) {
        return;
    }
    const int width = wanted["width"].toInt(), height = wanted["height"].toInt();
    if (width >= 640 && width <= 7680 && height >= 360 && height <= 4320) {
        preferences->width = width;
        preferences->height = height;
    }
    const int fps = wanted["fps"].toInt();
    if (fps >= 10 && fps <= 480) {
        preferences->fps = fps;
    }
    const int bitrate = wanted["bitrate"].toInt();
    if (bitrate >= 500 && bitrate <= 500000) {
        preferences->bitrateKbps = bitrate;
    }
    const QString codec = wanted["codec"].toString();
    if (codec == "auto") preferences->videoCodecConfig = StreamingPreferences::VCC_AUTO;
    else if (codec == "H.264") preferences->videoCodecConfig = StreamingPreferences::VCC_FORCE_H264;
    else if (codec == "HEVC") preferences->videoCodecConfig = StreamingPreferences::VCC_FORCE_HEVC;
    else if (codec == "AV1") preferences->videoCodecConfig = StreamingPreferences::VCC_FORCE_AV1;
    qInfo() << "CreteOS mode: reconnecting at" << preferences->width << "x" << preferences->height
            << preferences->fps << "fps" << preferences->bitrateKbps << "kbps";
}

void CreteIpc::reportLiveInput(int which, bool on)
{
    if (which < 0 || which > 3) {
        return;
    }
    if (on) m_LiveInput |= (1 << which);
    else m_LiveInput &= ~(1 << which);
    m_LiveInputKnown = true;
    QJsonObject message;
    message["type"] = "setting";
    message["key"] = liveInputKey(which);
    message["value"] = on;
    send(message);
}

void CreteIpc::reportMuted(bool muted)
{
    m_Muted = muted;
    QJsonObject message;
    message["type"] = "setting";
    message["key"] = "mute";
    message["value"] = muted;
    send(message);
}

void CreteIpc::reportStatsOverlay(bool enabled)
{
    m_StatsOverlay = enabled;
    QJsonObject message;
    message["type"] = "setting";
    message["key"] = "stats";
    message["value"] = enabled;
    send(message);
}

QJsonObject CreteIpc::settingsSnapshot() const
{
    QJsonObject stats;
    stats["key"] = "stats";
    stats["label"] = "Statistics";
    stats["kind"] = "toggle";
    stats["value"] = m_StatsOverlay.load();

    QJsonObject mute;
    mute["key"] = "mute";
    mute["label"] = "Mute";
    mute["kind"] = "toggle";
    mute["value"] = m_Muted.load();

    QJsonObject snapshot;
    snapshot["type"] = "settings";
    QJsonArray settings { stats, mute };
    if (m_LiveInputKnown) {
        for (int which = 0; which < 4; which++) {
            QJsonObject live;
            live["key"] = liveInputKey(which);
            live["kind"] = "toggle";
            live["value"] = (m_LiveInput.load() & (1 << which)) != 0;
            settings.append(live);
        }
    }
    snapshot["settings"] = settings;
    return snapshot;
}

void CreteIpc::onReadyRead()
{
    m_ReadBuffer.append(m_Socket->readAll());

    int newline;
    while ((newline = m_ReadBuffer.indexOf('\n')) >= 0) {
        QByteArray line = m_ReadBuffer.left(newline).trimmed();
        m_ReadBuffer.remove(0, newline + 1);
        if (line.isEmpty()) {
            continue;
        }

        QJsonParseError parseError;
        QJsonDocument document = QJsonDocument::fromJson(line, &parseError);
        if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
            qWarning() << "CreteOS mode: ignoring an unreadable command";
            continue;
        }
        handleCommand(document.object());
    }

    // A runaway sender must not grow the buffer forever.
    if (m_ReadBuffer.size() > 64 * 1024) {
        m_ReadBuffer.clear();
    }
}

void CreteIpc::handleCommand(const QJsonObject& command)
{
    const QString type = command["type"].toString();

    if (type == "cancel") {
        m_Cancelled = true;
        qInfo() << "CreteOS mode: cancel requested";
        if (m_SessionStarted && Session::get() != nullptr) {
            // Aborts a connection in progress and ends the SDL loop of a running stream.
            Session::get()->interrupt();
        }
        else {
            // Still finding the PC: Qt's loop is running, so quit through it.
            QMetaObject::invokeMethod(QCoreApplication::instance(), "quit", Qt::QueuedConnection);
        }
    }
    else if (type == "disconnect") {
        m_Disconnected = true;
        SDL_Event event = {};
        event.type = SDL_USEREVENT;
        event.user.code = SDL_CODE_CRETE_DISCONNECT;
        event.user.data1 = (void*)(uintptr_t)(command["quitHost"].toBool() ? 1 : 0);
        if (m_SessionStarted) {
            SDL_PushEvent(&event);
        }
        else {
            QMetaObject::invokeMethod(QCoreApplication::instance(), "quit", Qt::QueuedConnection);
        }
    }
    else if (type == "set") {
        const QString key = command["key"].toString();
        int live = -1;
        for (int which = 0; which < 4; which++) {
            if (key == liveInputKey(which)) live = which;
        }
        if (live >= 0 || key == "paste") {
            SDL_Event event = {};
            event.type = SDL_USEREVENT;
            event.user.code = live >= 0 ? SDL_CODE_CRETE_SET_INPUT : SDL_CODE_CRETE_PASTE;
            event.user.data1 = (void*)(intptr_t)live;
            event.user.data2 = (void*)(uintptr_t)(command["value"].toBool() ? 1 : 0);
            SDL_PushEvent(&event);
        }
        if (key == "stats" || key == "mute") {
            SDL_Event event = {};
            event.type = SDL_USEREVENT;
            event.user.code = key == "stats" ? SDL_CODE_CRETE_SET_STATS : SDL_CODE_CRETE_SET_MUTE;
            event.user.data1 = (void*)(uintptr_t)(command["value"].toBool() ? 1 : 0);
            SDL_PushEvent(&event);
        }
    }
    else if (type == "reconnect") {
        if (!m_SessionStarted || m_ReconnectPending) {
            return;
        }
        {
            QMutexLocker locker(&s_ErrorLock);
            m_Reconnect = command;
            m_FirstError.clear();
        }
        m_ReconnectPending = true;
        stage("Reconnecting");
        // End this stream only: the game keeps running on the PC.
        SDL_Event event = {};
        event.type = SDL_USEREVENT;
        event.user.code = SDL_CODE_CRETE_DISCONNECT;
        event.user.data1 = nullptr;
        SDL_PushEvent(&event);
    }
    else if (type == "get") {
        send(settingsSnapshot());
    }
}

void CreteIpc::sendEnded(const QString& fallbackReason)
{
    bool expected = false;
    if (!m_Ended.compare_exchange_strong(expected, true)) {
        return;
    }

    QString firstError;
    {
        QMutexLocker locker(&s_ErrorLock);
        firstError = m_FirstError;
    }

    QString reason;
    if (m_Cancelled) {
        reason = "cancelled";
    }
    else if (!firstError.isEmpty()) {
        reason = "error";
    }
    else if (m_Disconnected) {
        reason = "disconnected";
    }
    else if (!fallbackReason.isEmpty()) {
        reason = fallbackReason;
    }
    else {
        // The host ended the stream (the game quit) or the player used a key combo.
        reason = "ended";
    }

    QJsonObject message;
    message["type"] = "ended";
    message["reason"] = reason;
    if (!firstError.isEmpty() && !m_Cancelled) {
        message["message"] = firstError;
    }
    send(message);
}

void CreteIpc::finish(const QString& fallbackReason)
{
    sendEnded(fallbackReason);
    QMetaObject::invokeMethod(this, "flush", Qt::BlockingQueuedConnection);
    m_Thread->quit();
    m_Thread->wait(2000);
}
