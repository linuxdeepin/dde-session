// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef SESSIONLEADER_H
#define SESSIONLEADER_H

#include "org_freedesktop_systemd1_Manager.h"

#include <QDBusConnection>
#include <QDBusError>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariantMap>

#include <memory>

class Fifo;
class QDBusServiceWatcher;
class QElapsedTimer;
class QEventLoop;

/*!
 * @brief 管理 dde-session Leader 进程的启动与退出生命周期
 *
 * 负责在发布激活环境变量和启动 dde-session.target 前等待旧会话清理单元结束
 * （包含 session bus 断连重连），并在启动完成后监听 Session1 注销与维护 Leader FIFO。
 */
class SessionLeader : public QObject
{
    Q_OBJECT
public:
    explicit SessionLeader(QObject *parent = nullptr);
    ~SessionLeader() override;

    bool start();

private Q_SLOTS:
    void onSystemdStateChanged();
    void onUnitPropertiesChanged(const QString &interfaceName,
                                 const QVariantMap &changedProperties,
                                 const QStringList &invalidatedProperties);
    void onBusDisconnected();
    void onSessionServiceUnregistered();

private:
    enum class UnitWaitResult {
        Settled,
        Busy,
        Disconnected,
        Error,
    };

    static std::unique_ptr<org::freedesktop::systemd1::Manager> createSystemdManager(const QDBusConnection &bus);
    void connectSystemdSignals(QDBusConnection &bus, org::freedesktop::systemd1::Manager &systemd1);
    void waitWithTimeout(int timeoutMs);
    bool pauseBeforeReconnect(const QElapsedTimer &elapsed, int timeoutMs) const;

    UnitWaitResult queryUnitState(const QDBusConnection &bus,
                                  const QString &unitName,
                                  QString *blockingSummary) const;
    UnitWaitResult checkUnitsSettled(const QDBusConnection &bus,
                                     const QStringList &units,
                                     const QElapsedTimer &elapsed,
                                     QString *lastBlocking) const;

    QDBusError startSystemdUnit(org::freedesktop::systemd1::Manager &systemd1,
                                const QString &unitName,
                                const QString &jobMode) const;
    void setupExitWatcher();
    void startLeaderFifo();

    QEventLoop *m_waitLoop = nullptr;
    bool m_stateChanged = false;
    bool m_busDisconnected = false;
    std::unique_ptr<org::freedesktop::systemd1::Manager> m_systemd1;
    QDBusServiceWatcher *m_sessionWatcher = nullptr;
    std::shared_ptr<Fifo> m_fifo;
};

#endif // SESSIONLEADER_H
