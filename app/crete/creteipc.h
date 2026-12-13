#pragma once

// CreteOS mode (`stream <host> <app> --crete-ipc <pipe>`).
//
// CreteOS (the console shell that starts this client) owns everything the player sees
// around the stream: its launch cover stays up until our first rendered frame, its game
// menu replaces our overlay and combos, and its own screens show errors. This module is
// the private channel between the two: newline-delimited JSON over a local socket (a
// named pipe on Windows) that CreteOS creates and names on the command line.
//
// Client -> CreteOS
//   {"type":"hello","protocol":1,"pid":N,"version":"…","settings":[…]}
//   {"type":"stage","name":"…"}                 connecting steps (for the cover's line)
//   {"type":"connected"}                         the stream connection is up
//   {"type":"first-frame","width":W,"height":H} first rendered frame; the window is now uncloaked
//   {"type":"error","message":"…"}             why the stream failed (no dialog is shown)
//   {"type":"setting","key":"…","value":…}     a live setting changed
//   {"type":"paired"}                          pairing succeeded (`pair <PC> --pin N --crete-ipc …`)
//   {"type":"ended","reason":"…","message":"…"} last message before the process exits
//
// CreteOS -> client
//   {"type":"cancel"}                     stop connecting (or streaming) and exit
//   {"type":"disconnect","quitHost":bool} end the stream; quitHost also quits the host app
//   {"type":"set","key":"stats","value":bool}
//   {"type":"set","key":"mute","value":bool}      the stream's sound (live)
//   {"type":"set","key":"mouseMode"|"cursor"|"pointerLock"|"systemKeys","value":bool}
//        remote-desktop mouse, cursor shown, pointer locked to the window, Windows keys to the PC (live)
//   {"type":"set","key":"paste","value":true}     types the clipboard's text into the stream
//   {"type":"get"}                        answer with every setting
//   {"type":"reconnect","width":N,"height":N,"fps":N,"bitrate":kbps,"codec":"auto|H.264|HEVC|AV1"}
//        end the stream with the game left running and stream it again with this quality
//        (no "ended" in between; stage "Reconnecting", then first-frame again)
//
// Launch arguments besides --crete-ipc: --crete-title <game> names the stream window (Alt-Tab shows
// the game, not "Moonlight"), --crete-icon <exe> gives it that program's icon (CreteOS's).
//
// Without --crete-ipc nothing here runs and the client behaves exactly like upstream.

#include <QObject>
#include <QJsonObject>
#include <QString>

#include <atomic>

struct SDL_Window;
class QThread;
class StreamingPreferences;
class QLocalSocket;
class Session;

// SDL user event codes CreteOS commands use on the stream's SDL thread
// (SDL_CODE_FRAME_READY is 0; the session's other codes are small integers).
#define SDL_CODE_CRETE_DISCONNECT 0x4300
#define SDL_CODE_CRETE_SET_STATS  0x4301
#define SDL_CODE_CRETE_SET_MUTE   0x4302
#define SDL_CODE_CRETE_SET_INPUT  0x4303
#define SDL_CODE_CRETE_PASTE      0x4304

class CreteIpc : public QObject
{
    Q_OBJECT

public:
    // Parses --crete-ipc from the arguments and connects before anything else runs.
    static void startFromArguments(const QStringList& args);

    // The CreteOS channel, or nullptr when this is an ordinary Moonlight launch.
    static CreteIpc* get() { return s_Instance; }
    static bool enabled() { return s_Instance != nullptr; }

    // Thread-safe senders.
    void send(const QJsonObject& message);
    Q_INVOKABLE void stage(const QString& name);
    Q_INVOKABLE void error(const QString& message);
    void connected();

    // The launcher's and the session's signals, wired in one place.
    void attachLauncher(QObject* launcher);
    void attachSession(Session* session);

    // The stream window is created cloaked; the first rendered frame uncloaks it.
    void setStreamWindow(SDL_Window* window);
    void frameRendered(int width, int height);

    // Live settings (read on the SDL thread).
    bool statsOverlay() const { return m_StatsOverlay.load(); }
    void reportStatsOverlay(bool enabled);
    bool muted() const { return m_Muted.load(); }
    void reportMuted(bool muted);
    // The live input settings (SdlInputHandler::creteLiveSetting), reported from the SDL thread.
    void reportLiveInput(int which, bool on);
    static const char* liveInputKey(int which);

    // The stream window's name and icon (empty: Moonlight's own).
    QString windowTitle() const { return m_Title; }
    bool hasIcon() const { return !m_IconPath.isEmpty(); }

    // Pairing (`Moonlight.exe pair <PC> --pin N --crete-ipc …`): success, before the process exits.
    Q_INVOKABLE void paired();

    // A reconnect is waiting for the current session to be torn down (QML asks, then the launcher).
    Q_INVOKABLE bool reconnectPending() const { return m_ReconnectPending.load(); }
    void applyReconnect(StreamingPreferences* preferences);

    // Called once, when the process is about to exit. Blocks until the last message is written.
    void finish(const QString& fallbackReason);

private:
    explicit CreteIpc(const QString& pipeName);

    Q_INVOKABLE void connectPipe();
    Q_INVOKABLE void writeLine(const QByteArray& line);
    Q_INVOKABLE void flush();
    void onReadyRead();
    void handleCommand(const QJsonObject& command);
    void sendEnded(const QString& reason);
    QJsonObject settingsSnapshot() const;

    static CreteIpc* s_Instance;

    QString m_PipeName;
    QThread* m_Thread;
    QLocalSocket* m_Socket;
    QByteArray m_ReadBuffer;

    void* m_WindowHandle;
    std::atomic<bool> m_FirstFrameSent;
    std::atomic<bool> m_StatsOverlay;
    std::atomic<bool> m_Muted;
    std::atomic<int> m_LiveInput;      // bit per live input setting
    std::atomic<bool> m_LiveInputKnown;
    std::atomic<bool> m_ReconnectPending;
    QJsonObject m_Reconnect; // guarded by s_ErrorLock
    QString m_Title;
    QString m_IconPath;
    std::atomic<bool> m_Cancelled;
    std::atomic<bool> m_Disconnected;
    std::atomic<bool> m_Ended;
    std::atomic<bool> m_SessionStarted;
    QString m_FirstError;
};
