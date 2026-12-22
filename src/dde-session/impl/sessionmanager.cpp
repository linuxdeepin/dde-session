// SPDX-FileCopyrightText: 2021 - 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sessionmanager.h"
#include "inhibitor.h"
#include "inhibitor1adaptor.h"
#include "utils/utils.h"
#include "org_deepin_dde_Audio1_Sink.h"

#include <QCoreApplication>
#include <QDBusConnectionInterface>
#include <QDBusReply>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QStandardPaths>
#include <QJsonDocument>
#include <QProcess>
#include <QFile>
#include <QDBusPendingCall>
#include <QDBusPendingCallWatcher>
#include <QSocketNotifier>
#include <DConfig>
#include <QTimer>

#include <unistd.h>
#include <xcb/xcb.h>

using namespace Dtk::Core;

static const QString Performance = QStringLiteral("performance");
static const QString PowerSave = QStringLiteral("powersave");
static const QString LowBattery = QStringLiteral("lowBattery");

#define MASK_SERVICE(service) \
{\
    auto reply = m_systemd1ManagerInter->MaskUnitFiles(QStringList() << service, true, true);\
    if (reply.isError()) {\
    qWarning() << "failed to mask service: " << service << ", error: " << reply.error().name();\
    return;\
    }\
    }

#define UNMASK_SERVICE(service) \
{\
    auto reply = m_systemd1ManagerInter->UnmaskUnitFiles(QStringList() << service, true);\
    if (reply.isError()) {\
    qWarning() << "failed to unmask service: " << service << ", error: " << reply.error().name();\
    return;\
    }\
    }

#define START_SERVICE(service) \
{\
    auto reply = m_systemd1ManagerInter->StartUnit(service, "replace");\
    if (reply.isError()) {\
    qWarning() << "failed to start service: " << service << ", error: " << reply.error().name();\
    return;\
    }\
    }

#define STOP_SERVICE(service) \
{\
    auto reply = m_systemd1ManagerInter->StopUnit(service, "replace");\
    if (reply.isError()) {\
    qWarning() << "failed to stop service: " << service << ", error: " << reply.error().name();\
    return;\
    }\
    }

#define VIEW_SERVICE(service) \
{\
    QDBusPendingReply<QString> reply = m_systemd1ManagerInter->GetUnitFileState(service);\
    if (reply.isError()) {\
    qWarning() << "failed to get service state: " << service << ", error: " << reply.error().name();\
    return;\
    }\
    qDebug() << service << " state: " << reply.value();\
    }\

SessionManager::SessionManager(QObject *parent)
    : QObject(parent)
    , m_locked(false)
    , m_currentUid(QString::number(getuid()))
    , m_stage(0)
    , m_currentSessionPath("/")
    , m_audioInter(new org::deepin::dde::Audio1("org.deepin.dde.Audio1", "/org/deepin/dde/Audio1", QDBusConnection::sessionBus(), this))
    , m_login1ManagerInter(new org::freedesktop::login1::Manager("org.freedesktop.login1", "/org/freedesktop/login1", QDBusConnection::systemBus(), this))
    , m_login1UserInter(new org::freedesktop::login1::User("org.freedesktop.login1", m_login1ManagerInter->GetUser(getuid()).value().path(), QDBusConnection::systemBus(), this))
    , m_login1SessionInter(new org::freedesktop::login1::Session("org.freedesktop.login1", m_login1UserInter->display().path.path(), QDBusConnection::systemBus(), this))
    , m_systemd1ManagerInter(new org::freedesktop::systemd1::Manager("org.freedesktop.systemd1", "/org/freedesktop/systemd1", QDBusConnection::sessionBus(), this))
    , m_DBusInter(new org::freedesktop::DBus("org.freedesktop.DBus", "/org/freedesktop/DBus", QDBusConnection::sessionBus(), this))
    , m_isVM(detectVirtualMachine())
    , m_inCallRequestLock(false)
{
    initConnections();

    auto appearanceConfig = DConfig::create("org.deepin.dde.appearance", "org.deepin.dde.appearance", QString(), this);
    m_soundTheme = appearanceConfig->value("Sound_Theme", "deepin").toString();
    connect(appearanceConfig, &DConfig::valueChanged, this, [this, appearanceConfig] (const QString &key) {
        if (key == "Sound_Theme") {
            m_soundTheme = appearanceConfig->value("Sound_Theme", "deepin").toString();
        }
    });
    // 播放登录提示音
    if (canPlayEvent("desktop-login")) {
        playLoginSound();
    }
}

SessionManager::~SessionManager()
{
    for (auto cookie : m_inhibitorMap.keys()) {
        auto ih = m_inhibitorMap.value(cookie);
        QDBusConnection::sessionBus().unregisterObject(ih->GetClientId().path());
        ih->deleteLater();
        ih = nullptr;
        m_inhibitorMap.remove(cookie);
    }
}

void SessionManager::initConnections()
{
    // TODO: When the Active of login1 is changed to false,
    // it will not cause the ActiveChanged signal to send
    // because it is the same as the default value.
    // This is a DTK bug and the default value is not initialized.
    // Manually calling this interface will change the default default.
    const bool active = m_login1SessionInter->active();
    Q_UNUSED(active)

    connect(m_login1ManagerInter, &org::freedesktop::login1::Manager::PrepareForSleep, [=](bool sleep) {
        qDebug() << "system is preparing for sleep: " << sleep;
        if (!sleep) {
            // 唤醒后恢复之前的电源模式；只有活动会话才会真正写入
            recoverySystemPowerMode();
        }
    });

    connect(m_login1SessionInter, &org::freedesktop::login1::Session::ActiveChanged, [=](bool active) {
        qDebug() << "session active status changed to:" << active;
        if (active) {
            // 变为活动会话：恢复唤醒时未能处理的电源模式
            recoverySystemPowerMode();
        } else {
            // 变不活跃
            bool isPreparingForSleep = m_login1ManagerInter->preparingForSleep();
            if (!isPreparingForSleep) {
                qDebug() << "call objLoginSessionSelf.Lock";
                m_login1SessionInter->Lock();
            }
        }
    });

    connect(m_DBusInter, &org::freedesktop::DBus::NameOwnerChanged,
            [ = ](const QString &name, const QString &oldOwner, const QString &newOwner) {
        if (newOwner == "" && oldOwner != "" && name == oldOwner && name.startsWith(":")) {
            // uniq name lost
        }
    });

    // signal和method同名，可以采用直接关联的方式完成目的
    QDBusConnection::systemBus().connect("org.freedesktop.login1", m_login1UserInter->display().path.path(), "org.freedesktop.login1.Session"
                                         , "Lock", this, SLOT(handleLoginSessionLocked()));
    QDBusConnection::systemBus().connect("org.freedesktop.login1", m_login1UserInter->display().path.path(), "org.freedesktop.login1.Session"
                                         , "Unlock", this, SLOT(handleLoginSessionUnlocked()));
}

void SessionManager::prepareLogout(bool force)
{
    if (!force)
        launchAutostopScripts();

    stopSogouIme();
    stopLangSelector();
    stopAtSpiService();
    stopBAMFDaemon();
    stopRedshift();
    stopObexService();

    // 防止注销时，蓝牙音频设置没有断开连接
    disconnectAudioDevices();

    // 强制注销时不播放音乐
    if (!force && canPlayEvent("desktop-logout")) {
        playLogoutSound();
    } else {
        stopPulseAudioService();
    }
}

bool SessionManager::doLogout()
{
#ifndef QT_DEBUG
    auto reply = m_systemd1ManagerInter->StartUnit(QStringLiteral("dde-session-shutdown.target"),
                                                  QStringLiteral("replace-irreversibly"));
    reply.waitForFinished();
    if (reply.isError()) {
        qWarning() << "Failed to start session shutdown:" << reply.error();
        return false;
    }
    return true;
#else
    qInfo() << "Skipping logout in debug build";
    return false;
#endif
}

SessionManager *SessionManager::instance()
{
    static SessionManager instance;
    return &instance;
}

bool SessionManager::locked()
{
    return m_locked;
}

QString SessionManager::currentUid()
{
    return m_currentUid;
}

void SessionManager::setCurrentUid(QString uid)
{
    m_currentUid = uid;
}

Q_DECL_DEPRECATED int SessionManager::stage()
{
    return m_stage;
}

Q_DECL_DEPRECATED void SessionManager::setStage(int value)
{
    // TODO 待确定此属性的用途
    m_stage = value;
}

QDBusObjectPath SessionManager::currentSessionPath()
{
    m_currentSessionPath = m_login1UserInter->display().path;
    if (m_currentSessionPath.path().isEmpty()) {
        // 要保证 CurrentSessionPath 属性值的合法性
        m_currentSessionPath.setPath("/");
    }

    return m_currentSessionPath;
}

void SessionManager::setCurrentSessionPath(QDBusObjectPath value)
{
    m_currentSessionPath = value;
}

bool SessionManager::AllowSessionDaemonRun()
{
    // TODO: run org.deepin.dde.Daemon1.StartPart2
    return true;
}

bool SessionManager::CanHibernate()
{
    if (QString(getenv("POWER_CAN_SLEEP")) == "0" || m_isVM) {
        return false;
    }

    // 当前能否休眠
    QString canHibernate = m_login1ManagerInter->CanHibernate();
    return canHibernate == "yes";
}

bool SessionManager::CanLogout()
{
    return true;
}

bool SessionManager::CanReboot()
{
    QString canReboot = m_login1ManagerInter->CanReboot();
    return canReboot == "yes";
}

bool SessionManager::CanShutdown()
{
    QString canPowerOff = m_login1ManagerInter->CanPowerOff();
    return canPowerOff == "yes";
}

bool SessionManager::CanSuspend()
{
    if (QString(getenv("POWER_CAN_SLEEP")) == "0" || m_isVM) {
        return false;
    }

    // 检查内存休眠支持文件是否存在
    if (!QFile::exists("/sys/power/mem_sleep")) {
        return false;
    }

    // 当前能否待机
    QString canSuspend = m_login1ManagerInter->CanSuspend();
    return canSuspend == "yes";
}

/**
 * @brief SessionManager::GetInhibitors 遍历得到 Inhibitor 的路径列表，Inhibitor 是操作拦截器的意思，可以阻止一些由 flags 指定的操作。
 * @return ArrayofObjectPath: 返回一个包含 Inhibitors 路径名的数组
 */
QList<QDBusObjectPath> SessionManager::GetInhibitors()
{
    QList<QDBusObjectPath> list;
    for (auto ih : m_inhibitorMap.values()) {
        list << ih->GetClientId();
    }
    return list;
}

/**
 * @brief SessionManager::Inhibit 添加一个Inhibitor
 * @param appId: 发起操作的应用名
 * @param topLevelXid: 应用的上层ID
 * @param reason: 为什么添加Inhibit
 * @param flags: 标识符, 1 logout, 2 用户切换, 4 会话或系统休眠, 8 会话闲置
 * @return cookie: 返回inhibitor 的ID
 */
uint SessionManager::Inhibit(const QString &appId, uint topLevelXid, const QString &reason, uint flags)
{
    //  The flags parameter must include at least one of the following:
    //
    //    1: Inhibit logging out
    //    2: Inhibit user switching
    //    4: Inhibit suspending the session or computer
    //    8: Inhibit the session being marked as idle
    if (!(flags & 1 << 0)
            && !(flags & 1 << 1)
            && !(flags & 1 << 2)
            && !(flags & 1 << 3)){
        if (calledFromDBus())
            sendErrorReply(QDBusError::NotSupported, "flags not supported");
        return 0;
    }

    static uint index = 0;
    uint cookie = index;
    Inhibitor *ih = new Inhibitor(appId, topLevelXid, reason, flags, index++);
    new Inhibitor1Adaptor(ih);

    bool registered = QDBusConnection::sessionBus().registerObject(ih->GetClientId().path(), ih);
    if (!registered) {
        if (calledFromDBus())
            sendErrorReply(QDBusError::InvalidArgs, "export inhibit object failed");
        return cookie;
    }

    m_inhibitorMap.insert(cookie, ih);
    Q_EMIT InhibitorAdded(ih->GetClientId());
    return cookie;
}

/**
 * @brief SessionManager::IsInhibited 获取此 flag 代表的操作是否被拦截了。
 * @param flags: 传入的标识符
 * @return: flag 与Inhibitor中的交集存在true则返回,否则为false
 */
bool SessionManager::IsInhibited(uint flags)
{
    for (auto ih : m_inhibitorMap.values()) {
        if (ih->GetFlags() == flags)
            return true;
    }

    return false;
}

/**
 * @brief SessionManager::Uninhibit 根据id删除 Inhibitor,并取消在Dbus Session 上的注册,向Session Manager 发送信号
 * @param inhibitCookie: 待删除Inhibitor的id
 */
void SessionManager::Uninhibit(uint inhibitCookie)
{
    for (auto cookie : m_inhibitorMap.keys()) {
        if (cookie == inhibitCookie) {
            auto path = m_inhibitorMap.value(cookie)->GetClientId();
            QDBusConnection::sessionBus().unregisterObject(path.path());
            m_inhibitorMap.value(cookie)->deleteLater();
            m_inhibitorMap.remove(cookie);
            Q_EMIT InhibitorRemoved(path);
        }
    }
}

Q_DECL_DEPRECATED void SessionManager::Logout()
{
    Q_UNUSED(void());
}

Q_DECL_DEPRECATED void SessionManager::PowerOffChoose()
{
    Q_UNUSED(void());
}

Q_DECL_DEPRECATED void SessionManager::Reboot()
{
    Q_UNUSED(void())
}

bool SessionManager::Register(const QString &id)
{
    Q_UNUSED(id)
    return false;
}

void SessionManager::RequestHibernate()
{
    setTlpMode(Performance);
    QDBusPendingReply<> reply = m_login1ManagerInter->Hibernate(false);
    if (reply.isError()) {
        qWarning() << "failed to hibernate, error: " << reply.error().name();
    }

    // TODO: if has quick-black-screen config, need use dde black screen, else use dpms mode
    setDPMSMode(false);

    // NOTE: do we need it anymore?
    // if (Dconf::SetValue("com.deepin.dde.startdde", "", "quick-black-screen", false)) {
    //     setDPMSMode(false);
    // }
}

void SessionManager::RequestLock()
{
    if (Utils::IS_WAYLAND_DISPLAY) {
        // On Wayland the lock screen is owned by treeland and driven via logind.
        // The X11-only LockFront1 (dde-lock) has no provider here, so calling it
        // would hang on a 120s D-Bus activation timeout. Ask logind to lock.
        qDebug() << "RequestLock on wayland: ask logind to lock";
        m_login1SessionInter->Lock();
        m_inCallRequestLock = false;
        return;
    }

    QDBusInterface inter("org.deepin.dde.LockFront1", "/org/deepin/dde/LockFront1", "org.deepin.dde.LockFront1", QDBusConnection::sessionBus());
    
    // 使用异步调用方式防止当前线程阻塞
    QDBusPendingCall async = inter.asyncCall("Show");
    QDBusPendingCallWatcher *watcher = new QDBusPendingCallWatcher(async, this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this](QDBusPendingCallWatcher *watcher) {
        QDBusPendingReply<> reply = *watcher;
        if (reply.isError()) {
            qWarning() << "failed to lock, async error: " << reply.error().message();
        }
        
        m_inCallRequestLock = false;
        watcher->deleteLater();
    });
}

void SessionManager::RequestLogout()
{
    qDebug() << "request logout";
    const auto finishLogout = [this] {
        prepareLogout(false);
        clearCurrentTty();
        return doLogout();
    };

    if (qEnvironmentVariable("XDG_SESSION_TYPE") == QStringLiteral("x11")) {
        if (m_logoutPending)
            return;
        m_logoutPending = true;

        // Use the timed overlay so a failed logout cannot leave input grabbed indefinitely.
        auto overlay = QDBusMessage::createMethodCall(QStringLiteral("org.deepin.dde.BlackScreen1"),
                                                      QStringLiteral("/org/deepin/dde/BlackScreen1"),
                                                      QStringLiteral("org.deepin.dde.BlackScreen1"),
                                                      QStringLiteral("setActive"));
        overlay << true;
        auto *watcher = new QDBusPendingCallWatcher(QDBusConnection::sessionBus().asyncCall(overlay, 1500), this);
        connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, overlay, finishLogout](QDBusPendingCallWatcher *call) mutable {
            call->deleteLater();
            if (call->isError())
                qWarning() << "Logout overlay unavailable, continuing logout:" << call->error();

            if (!finishLogout()) {
                overlay.setAutoStartService(false);
                overlay.setArguments({false});
                QDBusConnection::sessionBus().call(overlay, QDBus::NoBlock);
            }
            m_logoutPending = false;
        });
        return;
    }

    finishLogout();
}

void SessionManager::RequestReboot()
{
    setTlpMode(Performance);
    reboot(true);
}

void SessionManager::RequestShutdown()
{
    setTlpMode(Performance);
    shutdown(true);
}

void SessionManager::RequestSuspend()
{
    if (QFile("/etc/deepin/no_suspend").exists()) {
        QThread::sleep(1);
        setDPMSMode(false);
        return;
    }

    setTlpMode(Performance);

    QDBusPendingReply<> reply = m_login1ManagerInter->Suspend(false);
    if (reply.isError()) {
        qWarning() << "failed to suspend, error:" << reply.error().name();
    }
}

void SessionManager::SetLocked(bool lock)
{
    const auto pid = connection().interface()->servicePid(message().service());
    if (!pid.isValid() || pid.value() == 0) {
        qWarning() << "SetLocked: failed to get caller PID";
        return;
    }

    // 仅允许 dde-lock 调用，不使用调用者可修改的命令行判断身份。
    const QString executable = QFile::symLinkTarget(QStringLiteral("/proc/%1/exe").arg(pid.value()));
    if (executable != QStringLiteral("/usr/bin/dde-lock")
            && executable != QStringLiteral("/usr/libexec/deepin/dde-lock")) {
        qWarning() << "SetLocked: illegal caller:" << executable;
        return;
    }

    m_locked = lock;
    emitLockChanged(m_locked);
}

Q_DECL_DEPRECATED void SessionManager::Shutdown()
{
    Q_UNUSED(void())
}

/**
 * @brief SessionManager::ToggleDebug
 * @note 允许在运行时打开debug日志输出，使得不用重启即可获取部分重要日志
 */
void SessionManager::ToggleDebug()
{
    QLoggingCategory::installFilter([] (QLoggingCategory *category) {
        category->setEnabled(QtDebugMsg, true);
    });
}

void SessionManager::prepareShutdown(bool force)
{
    stopSogouIme();
    stopBAMFDaemon();
    preparePlayShutdownSound();
    stopPulseAudioService();

    if (force) {
        // 直接停止session,默认不会等待应用程序准备完成，强制关机
        EXEC_COMMAND("/usr/bin/dde-am"
                 , QStringList()
                 << "-c"
                 << "/usr/libexec/dde-session-ctl"
                 << "--"
                 << "--shutdown");
    }
}

void SessionManager::clearCurrentTty()
{
    QDBusInterface inter("org.deepin.dde.Daemon1", "/org/deepin/dde/Daemon1", "org.deepin.dde.Daemon1", QDBusConnection::systemBus(), this);
    const QDBusMessage &msg = inter.call("ClearTty", m_login1SessionInter->vTNr());
    if (!msg.errorMessage().isEmpty())
        qWarning() << "failed to clear tty, error: " << msg.errorMessage();
}

void SessionManager::init()
{
    qInfo() << "session manager init";
    // TODO recover

    startAtSpiService();
    startObexService();

    if (!Utils::IS_WAYLAND_DISPLAY) {
        watchXConnection();
    }
    
    QTimer::singleShot(0, this, [this] { 
        recoverySystemPowerMode(); 
    });

    qInfo() << "session manager init finished";
}

void SessionManager::watchXConnection()
{
    xcb_connection_t *conn = xcb_connect(nullptr, nullptr);
    if (xcb_connection_has_error(conn)) {
        qWarning() << "watchXConnection: failed to connect to X server";
        xcb_disconnect(conn);
        return;
    }

    int fd = xcb_get_file_descriptor(conn);
    auto *notifier = new QSocketNotifier(fd, QSocketNotifier::Read, this);
    connect(notifier, &QSocketNotifier::activated, this, [=]() {
        // 排空所有待处理事件
        xcb_generic_event_t *ev;
        while ((ev = xcb_poll_for_event(conn)) != nullptr) {
            free(ev);
        }
        // 若连接已断开则触发登出
        if (xcb_connection_has_error(conn)) {
            qWarning() << "X connection closed, logging out";
            notifier->setEnabled(false);
            xcb_disconnect(conn);
            doLogout();
        }
    });
}

void SessionManager::stopSogouIme()
{
    // TODO 使用kill函数杀死进程，前提是进程存在
    EXEC_COMMAND("pkill"
                 , QStringList()
                 << "-ef"
                 << "sogouImeService");
}

void SessionManager::stopLangSelector()
{
    // TODO 待优化，可以跟随当前用户一同退出
    EXEC_COMMAND("pkill"
                 , QStringList()
                 << "-ef"
                 << "-u"
                 << QString::number(getuid()) << "/usr/lib/deepin-daemon/langselector"
                 );
}


void SessionManager::launchAutostopScripts()
{
    QStringList paths;
    paths.append(QStandardPaths::standardLocations(QStandardPaths::ConfigLocation).first()+ QDir::separator() + "autostop");
    paths.append("/etc/xdg/autostop");

    for (const auto &path : paths) {
        QDir scriptDir(path);
        const QFileInfoList fileInfos = scriptDir.entryInfoList(QDir::Files | QDir::Executable);
        for (const auto &info : fileInfos) {
            const QString script = info.absoluteFilePath();
            qDebug() << "[autostop] script will be launched: " << script;
            QProcess process;
            process.start(script);
            if (!process.waitForFinished(-1)) {
                qWarning() << "[autostop] failed to run:" << script << process.errorString();
            } else if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) {
                qWarning() << "[autostop] script failed:" << script << process.exitCode();
            }
        }
    }
}

void SessionManager::startAtSpiService()
{
    UNMASK_SERVICE(AT_SPI_SERVICE);
    START_SERVICE(AT_SPI_SERVICE);
    VIEW_SERVICE(AT_SPI_SERVICE);
}

void SessionManager::stopAtSpiService()
{
    MASK_SERVICE(AT_SPI_SERVICE);
    VIEW_SERVICE(AT_SPI_SERVICE);
}

void SessionManager::startObexService()
{
    UNMASK_SERVICE(OBEX_SERVICE);
    START_SERVICE(OBEX_SERVICE);
    VIEW_SERVICE(OBEX_SERVICE);
}

QString SessionManager::getAudioServerBackend()
{
    QStringList audioServers = {PULSEAUDIO_SERVICE, PIPEWIRE_SOCKET};
    QString currentAudioServer;

    for (auto server : audioServers) {
        QDBusPendingReply<QString> reply = m_systemd1ManagerInter->GetUnitFileState(server);
        if (!reply.isError() && (reply.value() == QStringLiteral("enabled"))) {
            currentAudioServer = server;
            break;
        }
    }

    return currentAudioServer;
}

void SessionManager::stopObexService()
{
    MASK_SERVICE(OBEX_SERVICE);
    VIEW_SERVICE(OBEX_SERVICE);
}

void SessionManager::stopPulseAudioService()
{
    QDBusInterface interface("org.deepin.dde.Audio1"
                              , "/org/deepin/dde/Audio1"
                              , "org.deepin.dde.Audio1"
                              , QDBusConnection::sessionBus(), this);
    interface.setTimeout(1000);
    auto msg = interface.call("NoRestartPulseAudio");
    if (!msg.errorMessage().isEmpty())
        qWarning() << "error: " << msg.errorMessage();
    msg = interface.call("StopAudioService");
    if (!msg.errorMessage().isEmpty())
        qWarning() << "error: " << msg.errorMessage();
}

void SessionManager::stopBAMFDaemon()
{
    STOP_SERVICE(BAMFDAEMON_SERVICE);
    VIEW_SERVICE(BAMFDAEMON_SERVICE);
}

void SessionManager::stopRedshift()
{
    STOP_SERVICE(REDSHIFT_SERVICE);
    VIEW_SERVICE(REDSHIFT_SERVICE);
}

void SessionManager::disconnectAudioDevices()
{
    auto msg = QDBusInterface("org.deepin.dde.Bluetooth1"
                              , "/org/deepin/dde/Bluetooth1"
                              , "org.deepin.dde.Bluetooth1"
                              , QDBusConnection::systemBus(), this)
            .call("DisconnectAudioDevices");
    if (!msg.errorMessage().isEmpty()) {
        qWarning() << "error: " << msg.errorMessage();
    } else {
        qDebug() << "success to disconnect audio devices";
    }
}

// 准备好关机时的音频文件
void SessionManager::preparePlayShutdownSound()
{
    const QString &soundFile = "/tmp/deepin-shutdown-sound.json";

    const QString &event = "system-shutdown";
    bool canPlay = canPlayEvent(event);
    QString device; // TODO

    QJsonObject obj;
    obj["Event"] = event;
    obj["CanPlay"] = canPlay;
    obj["Theme"] = m_soundTheme;
    obj["Device"] = device;

    QFile file(soundFile);
    if (file.open(QIODevice::WriteOnly)) {
        file.write(QJsonDocument(obj).toJson());
        file.close();
    } else {
        qWarning() << "failed to save shutdown sound config";
    }
}

bool SessionManager::canPlayEvent(const QString &event)
{
    if (event == SOUND_EFFECT_ENABLED_KEY || event == SOUND_EFFECT_PLAYER_KEY) {
        return false;
    }

    const QString service = "org.deepin.dde.SoundEffect1";
    const QString path = "/org/deepin/dde/SoundEffect1";
    const QString interface = "org.freedesktop.DBus.Properties";
    const QString methodInterface = "org.deepin.dde.SoundEffect1";

    QDBusInterface dbusInterface(service, path, interface, QDBusConnection::sessionBus());
    QDBusReply<QDBusVariant> enabledReply = dbusInterface.call("Get", service, "Enabled");
    if (enabledReply.isValid()) {
        QVariant result = enabledReply.value().variant();
        if (!result.toBool()) {
            return false;
        }
    } else {
        qWarning() << "Failed to call Get:" << enabledReply.error().message();
        return false;
    }

    QDBusInterface methodInterfaceObj(service, path, methodInterface, QDBusConnection::sessionBus());
    if (!methodInterfaceObj.isValid()) {
        return false;
    }

    QDBusReply<bool> isSoundEnabledReply = methodInterfaceObj.call("IsSoundEnabled", event);
    if (isSoundEnabledReply.isValid()) {
        return isSoundEnabledReply.value();
    }

    qWarning() << "Failed to call IsSoundEnabled:" << event << isSoundEnabledReply.error().message();
    return false;
}

void SessionManager::playLoginSound()
{
    const QString audioServer = getAudioServerBackend();
    UNMASK_SERVICE(audioServer);
    START_SERVICE(audioServer);

    const QString &tempDir = QStandardPaths::writableLocation(QStandardPaths::TempLocation);
    if (tempDir.isEmpty())
        return;

    // 存在此文件说明已经播放过
    const QString &markFile = tempDir + QDir::separator() + "startdde-login-sound-mark";
    if (QFile(markFile).exists())
        return;

    // 获取自动登录的账户
    auto getLightdmAutoLoginUser = [ = ] {
        QSettings settings("/etc/lightdm/lightdm.conf", QSettings::IniFormat);
        settings.beginGroup("Seat:*");
        if (!settings.allKeys().contains("autologin-user"))
            return QString();

        return settings.value("autologin-user").toString();
    };

    // 当前用户不是自动登录用户时，不需要播放
    const QString &autoLoginUser = getLightdmAutoLoginUser();
    if (autoLoginUser.isEmpty() || m_login1UserInter->name() != autoLoginUser)
        return;

    qInfo() << "play system sound: desktop-login";
    playSoundAutoLogin("desktop-login");

    // 播放后创建文件
    QFile file(markFile);
    if (!file.open(QIODevice::WriteOnly)) {
        qWarning() << "failed to create mark file";
        return;
    }
    file.close();
}

void SessionManager::playLogoutSound()
{
    auto sink = m_audioInter->defaultSink();
    if (sink.path().isEmpty()) {
        qDebug() << "no default sink";
        stopPulseAudioService();
        return;
    }

    auto sinkInter = new org::deepin::dde::audio1::Sink(
                "org.deepin.dde.Audio1"
                , sink.path()
                , QDBusConnection::sessionBus()
                , this);
    if (sinkInter->mute()) {
        qDebug() << "default sink is mute";
        stopPulseAudioService();
        return;
    }

    // 始终在注销前退出pulseaudio服务
    stopPulseAudioService();

    playSoundLogout("desktop-logout");
}

void SessionManager::setDPMSMode(bool on)
{
    if (Utils::IS_WAYLAND_DISPLAY) {
        // TODO
        // EXEC_COMMAND("dde_wldpms", QStringList() << "-s" << (on ? "On" : "Off"));
    } else {
        // TODO 可通过Xlib发送对应请求实现此功能
        EXEC_COMMAND("xset", QStringList() << "dpms" << "force" << (on ? "on" : "off"));
    }
}

void SessionManager::setTlpMode(const QString &mode)
{
    qInfo() << "setTlpMode mode:" << mode;
    QDBusInterface inter("org.deepin.dde.Power1", "/org/deepin/dde/Power1", "org.deepin.dde.Power1", QDBusConnection::systemBus());
    inter.setTimeout(3000); // 3秒超时，防止关机流程被阻塞
    QDBusMessage reply = inter.call("SetTlpMode", mode);
    if (reply.type() == QDBusMessage::ErrorMessage) {
        qWarning() << "SetTlpMode failed:" << reply.errorMessage();
    }
}

void SessionManager::recoverySystemPowerMode()
{
    // 电源模式是系统级的，只有活动会话可以恢复，否则会与活动会话冲突
    if (!m_login1SessionInter->active())
        return;

    qInfo() << "recoverySystemPowerMode";
    QDBusInterface inter("org.deepin.dde.Power1", "/org/deepin/dde/Power1",
                         "org.freedesktop.DBus.Properties", QDBusConnection::systemBus());

    // 获取 TlpMode
    QDBusMessage tlpMsg = inter.call("Get", "org.deepin.dde.Power1", "TlpMode");
    QString tlpMode;
    if (tlpMsg.type() == QDBusMessage::ReplyMessage) {
        tlpMode = tlpMsg.arguments().value(0).value<QDBusVariant>().variant().toString();
    } else {
        qWarning() << "Get DBus property TlpMode failed:" << tlpMsg.errorMessage();
        return;
    }

    // 获取 Mode
    QDBusMessage modeMsg = inter.call("Get", "org.deepin.dde.Power1", "Mode");
    QString mode;
    if (modeMsg.type() == QDBusMessage::ReplyMessage) {
        mode = modeMsg.arguments().value(0).value<QDBusVariant>().variant().toString();
    } else {
        qWarning() << "Get DBus property Mode failed:" << modeMsg.errorMessage();
        return;
    }

    qInfo() << "DBus property of TlpMode:" << tlpMode << ", Mode:" << mode;

    if (mode == tlpMode)
        return;

    // 如果目标是节能模式，检查电池状态决定是否需要切换到低电量模式
    if (mode == PowerSave) {
        QDBusMessage batteryMsg = inter.call("Get", "org.deepin.dde.Power1", "HasBattery");
        if (batteryMsg.type() == QDBusMessage::ReplyMessage) {
            bool hasBattery = batteryMsg.arguments().value(0).value<QDBusVariant>().variant().toBool();
            if (hasBattery) {
                QDBusMessage capacityMsg = inter.call("Get", "org.deepin.dde.Power1", "BatteryCapacity");
                if (capacityMsg.type() == QDBusMessage::ReplyMessage) {
                    double batteryCapacity = capacityMsg.arguments().value(0).value<QDBusVariant>().variant().toDouble();
                    if (batteryCapacity <= 20.0) {
                        mode = LowBattery;
                    }
                }
            }
        }
    }

    if (mode == tlpMode)
        return;
    // 读取属性期间会话可能已变为非活动，等下次激活时再恢复
    if (!m_login1SessionInter->active())
        return;
    setTlpMode(mode);
}

void SessionManager::startBlackWidget()
{
    if (Utils::IS_WAYLAND_DISPLAY) {
        qInfo() << "skip start blackwidget on wayland";
        return;
    }

    qInfo() << "start dde-blackwidget nodbus for shutdown";
    QDBusPendingReply<QDBusObjectPath> reply =
        m_systemd1ManagerInter->StartUnit(QStringLiteral("dde-blackwidget-nodbus.service"),
                                          QStringLiteral("replace"));
    reply.waitForFinished();
    if (reply.isError()) {
        qWarning() << "failed to start dde-blackwidget-nodbus.service:"
                   << reply.error().name()
                   << reply.error().message();
    }
}

void SessionManager::shutdown(bool force)
{
    startBlackWidget();
    prepareShutdown(force);
    clearCurrentTty();

    QDBusPendingReply<> reply = m_login1ManagerInter->PowerOff(false);
    if (reply.isError()) {
        qWarning() << "failed to power off, error: " << reply.error().name();
    }

    qApp->quit();
}

void SessionManager::reboot(bool force)
{
    startBlackWidget();
    prepareShutdown(force);
    clearCurrentTty();

    QDBusPendingReply<> reply = m_login1ManagerInter->Reboot(false);
    if (reply.isError()) {
        qWarning() << "failed to reboot, error: " << reply.error().name();
    }

    qApp->quit();
}

void SessionManager::emitLockChanged(bool locked)
{
   QDBusMessage msg = QDBusMessage::createSignal("/org/deepin/dde/SessionManager1", "org.freedesktop.DBus.Properties", "PropertiesChanged");
   QList<QVariant> arguments;
   arguments.push_back("org.deepin.dde.SessionManager1");
   QVariantMap changedProps;
   changedProps.insert("Locked", locked);
   arguments.push_back(changedProps);
   arguments.push_back(QStringList());
   msg.setArguments(arguments);
   QDBusConnection::sessionBus().send(msg);

   Q_EMIT LockedChanged(locked);
}

void SessionManager::emitStageChanged(int state)
{
    Q_UNUSED(state);
    // TODO 可能这个属性已经没用了，确认一下就可以删了
}

void SessionManager::emitCurrentSessionPathChanged(QDBusObjectPath path)
{
    Q_UNUSED(path);
    // 这个属性不会变化
}

void SessionManager::emitCurrentUidChanged(QString uid)
{
    Q_UNUSED(uid);
     // 这个属性不会变化
}

// 自动登录时session已经启动了，不能使用alsa，会和通过pa或者pipewire抢占通道，导致音频模块异常
inline void SessionManager::playSoundAutoLogin(const QString &event)
{
    QDBusInterface soundPlayerInter("org.deepin.dde.SoundEffect1", "/org/deepin/dde/SoundEffect1",
        "org.deepin.dde.SoundEffect1", QDBusConnection::sessionBus());
    QDBusMessage reply = soundPlayerInter.call("PlaySound", event);
    if (reply.type() == QDBusMessage::ErrorMessage) {
        qWarning() << "Failed to call Play:" << event << reply.errorMessage();
    }
}

// 注销时，不能使用pa或者pipewire，因为session可能会退出，导致没有音效，应该直接使用alsa
inline void SessionManager::playSoundLogout(const QString &event)
{
    QDBusInterface soundPlayerInter("org.deepin.dde.SoundThemePlayer1", "/org/deepin/dde/SoundThemePlayer1",
        "org.deepin.dde.SoundThemePlayer1", QDBusConnection::systemBus());
    QDBusMessage reply = soundPlayerInter.call("Play", m_soundTheme, event, QString());
    if (reply.type() == QDBusMessage::ErrorMessage) {
        qWarning() << "Failed to call Play:" << event << reply.errorMessage();
    }
}

void SessionManager::handleLoginSessionLocked()
{
    qDebug() << "login session locked." << locked();
    // 在特殊情况下，比如用 dde-switchtogreeter 命令切换到 greeter, 即切换到其他 tty
    // 此时同步的 DBus RequestLock 方法不能立即返回，需要使用异步调用避免阻塞主线程。

    // 如果已经锁定，则立即返回
    if (locked()) {
        qDebug() << "already locked";
        return;
    }

    if (Utils::IS_WAYLAND_DISPLAY) {
        // On Wayland treeland shows the lock screen on this same logind Lock
        // signal; only sync local state here (calling RequestLock would loop).
        qDebug() << "handleLoginSessionLocked on wayland: sync local state";
        m_locked = true;
        emitLockChanged(true);
        return;
    }

    // 防止短时间内多次同时调用 RequestLock
    if (m_inCallRequestLock) {
        qDebug() << "handleLoginSessionLocked inCall is true, return";
        return;
    }
    
    m_inCallRequestLock = true;
    
    qDebug() << "handleLoginSessionLocked call RequestLock begin (async)";
    RequestLock();
}

void SessionManager::handleLoginSessionUnlocked()
{
    qDebug() << "login session unlocked.";

    if (Utils::IS_WAYLAND_DISPLAY) {
        // On Wayland there is no X11 LockFront1 process to kill; only sync state.
        qDebug() << "handleLoginSessionUnlocked on wayland: sync local state";
        m_locked = false;
        emitLockChanged(false);
        Q_EMIT Unlock();
        return;
    }

    bool sessionActive = m_login1SessionInter->active();
    if (sessionActive) {
        Q_EMIT Unlock();
    } else {
        // 图形界面 session 不活跃，此时采用 kill 掉锁屏前端的特殊操作，
        // 如果不 kill 掉它，则一旦 session 变活跃，锁屏前端会在很近的时间内执行锁屏和解锁，
        // 会使用系统通知报告锁屏失败。 而在此种特殊情况下 kill 掉它，并不会造成明显问题。
        do {
            org::freedesktop::DBus dbusInter("org.freedesktop.DBus", "/org/freedesktop/DBus", QDBusConnection::sessionBus());
            QDBusPendingReply<QString> ownerReply = dbusInter.GetNameOwner("org.deepin.dde.LockFront1");
            if (ownerReply.isError()) {
                qWarning() << "failed to get lockFront service owner";
                return;
            }
            const QString &owner = ownerReply.value();

            QDBusPendingReply<uint> pidReply = dbusInter.GetConnectionUnixProcessID(owner);
            if (pidReply.isError()) {
                qWarning() << "failed to get lockFront service pid";
                return;
            }
            uint pid = pidReply.value();

            // 默认发送 SIGTERM, 礼貌的退出信号
            EXEC_COMMAND("kill", QStringList() << QString::number(pid));

            Q_EMIT Unlock();
        } while (false);

        m_locked = false;
        emitLockChanged(false);
    }
}

bool SessionManager::detectVirtualMachine() {
    QProcess process;
    process.start("/usr/bin/systemd-detect-virt", QStringList());
    process.waitForFinished(-1);
    
    if (process.exitCode() != 0) {
        qWarning() << "Failed to detect virtual machine, error:" << process.errorString();
        return false;
    }
    
    QString name = QString::fromUtf8(process.readAllStandardOutput()).trimmed();
    return name != "none" && !name.isEmpty();
}
