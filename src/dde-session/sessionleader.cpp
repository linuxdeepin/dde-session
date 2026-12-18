// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sessionleader.h"

#include "environmentsmanager.h"
#include "org_freedesktop_login1_Manager.h"
#include "org_freedesktop_login1_Session.h"
#include "utils/fifo.h"

#include <QCoreApplication>
#include <QDBusArgument>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QDBusPendingReply>
#include <QDBusServiceWatcher>
#include <QDebug>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QScopeGuard>
#include <QThread>
#include <QThreadPool>
#include <QTimer>

#include <unistd.h>

namespace {
constexpr int StartupTimeoutMs = 60000;
constexpr int ReconnectRetryIntervalMs = 100;

const QStringList &teardownUnits()
{
    static const QStringList units = {
        QStringLiteral("dde-session-shutdown.target"),
        QStringLiteral("dde-session-shutdown.service"),
        QStringLiteral("dde-session-manager.service"),
        QStringLiteral("dde-session.target"),
        QStringLiteral("dde-session-exit-task.service"),
    };
    return units;
}

int remainingTimeMs(const QElapsedTimer &elapsed, int timeoutMs)
{
    return static_cast<int>(qMax<qint64>(0, timeoutMs - elapsed.elapsed()));
}

bool isDisconnectError(const QDBusConnection &bus, const QString &errorName)
{
    return !bus.isConnected()
            || errorName == QStringLiteral("org.freedesktop.DBus.Error.Disconnected")
            || errorName == QStringLiteral("org.freedesktop.DBus.Error.NoReply")
            || errorName == QStringLiteral("org.freedesktop.DBus.Error.ServiceUnknown");
}

// Explicit logout ends the session; release its logind session so the
// session scope does not remain closing/abandoned after dde-session exits.
void terminateCurrentLoginSession()
{
    org::freedesktop::login1::Manager login1Manager(
            QStringLiteral("org.freedesktop.login1"),
            QStringLiteral("/org/freedesktop/login1"),
            QDBusConnection::systemBus());
    QDBusPendingReply<QDBusObjectPath> pathResult = login1Manager.GetSessionByPID(static_cast<uint>(getpid()));
    pathResult.waitForFinished();
    if (pathResult.isError()) {
        qWarning() << "failed to resolve login1 session:" << pathResult.error().name()
                   << pathResult.error().message();
        return;
    }

    const QString sessionPath = pathResult.value().path();
    if (sessionPath.isEmpty() || sessionPath == QStringLiteral("/")) {
        qWarning() << "invalid login1 session path:" << sessionPath;
        return;
    }

    org::freedesktop::login1::Session login1Session(
            QStringLiteral("org.freedesktop.login1"),
            sessionPath,
            QDBusConnection::systemBus());
    QDBusPendingReply<> reply = login1Session.Terminate();
    reply.waitForFinished();
    if (reply.isError()) {
        qWarning() << "failed to terminate login1 session:" << sessionPath
                   << reply.error().name() << reply.error().message();
    } else {
        qInfo() << "terminated login1 session:" << sessionPath;
    }
}
} // namespace

SessionLeader::SessionLeader(QObject *parent)
    : QObject(parent)
{
}

SessionLeader::~SessionLeader() = default;

std::unique_ptr<org::freedesktop::systemd1::Manager> SessionLeader::createSystemdManager(const QDBusConnection &bus)
{
    return std::unique_ptr<org::freedesktop::systemd1::Manager>(
        new org::freedesktop::systemd1::Manager(QStringLiteral("org.freedesktop.systemd1"),
                                                QStringLiteral("/org/freedesktop/systemd1"),
                                                bus));
}

void SessionLeader::connectSystemdSignals(QDBusConnection &bus, org::freedesktop::systemd1::Manager &systemd1)
{
    bus.connect(QString(),
                QStringLiteral("/org/freedesktop/DBus/Local"),
                QStringLiteral("org.freedesktop.DBus.Local"),
                QStringLiteral("Disconnected"),
                this,
                SLOT(onBusDisconnected()));
    bus.connect(QStringLiteral("org.freedesktop.systemd1"),
                QString(),
                QStringLiteral("org.freedesktop.DBus.Properties"),
                QStringLiteral("PropertiesChanged"),
                this,
                SLOT(onUnitPropertiesChanged(QString,QVariantMap,QStringList)));
    connect(&systemd1, &org::freedesktop::systemd1::Manager::JobRemoved,
            this, &SessionLeader::onSystemdStateChanged);
    connect(&systemd1, &org::freedesktop::systemd1::Manager::UnitRemoved,
            this, &SessionLeader::onSystemdStateChanged);
}

void SessionLeader::onSystemdStateChanged()
{
    m_stateChanged = true;
    if (m_waitLoop)
        m_waitLoop->quit();
}

void SessionLeader::onUnitPropertiesChanged(const QString &interfaceName,
                                            const QVariantMap &changedProperties,
                                            const QStringList &invalidatedProperties)
{
    Q_UNUSED(changedProperties)
    Q_UNUSED(invalidatedProperties)
    if (interfaceName == QStringLiteral("org.freedesktop.systemd1.Unit"))
        onSystemdStateChanged();
}

void SessionLeader::onBusDisconnected()
{
    m_busDisconnected = true;
    if (m_waitLoop)
        m_waitLoop->quit();
}

void SessionLeader::waitWithTimeout(int timeoutMs)
{
    if (timeoutMs <= 0)
        return;

    QEventLoop loop;
    m_waitLoop = &loop;
    const auto clearLoop = qScopeGuard([this] { m_waitLoop = nullptr; });

    QTimer timer;
    timer.setSingleShot(true);
    connect(&timer, &QTimer::timeout, &loop, &QEventLoop::quit);
    timer.start(timeoutMs);

    if (!m_stateChanged && !m_busDisconnected)
        loop.exec();
}

bool SessionLeader::pauseBeforeReconnect(const QElapsedTimer &elapsed, int timeoutMs) const
{
    const int remaining = remainingTimeMs(elapsed, timeoutMs);
    if (remaining <= 0)
        return false;

    QEventLoop delayLoop;
    QTimer::singleShot(qMin(ReconnectRetryIntervalMs, remaining), &delayLoop, &QEventLoop::quit);
    delayLoop.exec();
    return remainingTimeMs(elapsed, timeoutMs) > 0;
}

SessionLeader::UnitWaitResult SessionLeader::queryUnitState(const QDBusConnection &bus,
                                                            const QString &unitName,
                                                            QString *blockingSummary) const
{
    QDBusMessage getUnit = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.systemd1"),
        QStringLiteral("/org/freedesktop/systemd1"),
        QStringLiteral("org.freedesktop.systemd1.Manager"),
        QStringLiteral("GetUnit"));
    getUnit << unitName;

    const QDBusMessage unitReply = bus.call(getUnit);
    if (unitReply.type() == QDBusMessage::ErrorMessage) {
        if (unitReply.errorName() == QStringLiteral("org.freedesktop.systemd1.NoSuchUnit"))
            return UnitWaitResult::Settled;
        if (isDisconnectError(bus, unitReply.errorName()))
            return UnitWaitResult::Disconnected;
        qWarning() << "failed to query systemd unit:" << unitName
                   << unitReply.errorName() << unitReply.errorMessage();
        return UnitWaitResult::Error;
    }

    const QDBusObjectPath unitPath = unitReply.arguments().value(0).value<QDBusObjectPath>();
    if (unitPath.path().isEmpty()) {
        qWarning() << "GetUnit returned an empty object path for:" << unitName;
        return UnitWaitResult::Error;
    }

    QDBusMessage getProps = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.systemd1"),
        unitPath.path(),
        QStringLiteral("org.freedesktop.DBus.Properties"),
        QStringLiteral("GetAll"));
    getProps << QStringLiteral("org.freedesktop.systemd1.Unit");

    const QDBusMessage propsReply = bus.call(getProps);
    if (propsReply.type() == QDBusMessage::ErrorMessage) {
        if (propsReply.errorName() == QStringLiteral("org.freedesktop.DBus.Error.UnknownObject")
            || propsReply.errorName() == QStringLiteral("org.freedesktop.systemd1.NoSuchUnit")) {
            return UnitWaitResult::Settled;
        }
        if (isDisconnectError(bus, propsReply.errorName()))
            return UnitWaitResult::Disconnected;
        qWarning() << "failed to query unit properties:" << unitName
                   << propsReply.errorName() << propsReply.errorMessage();
        return UnitWaitResult::Error;
    }

    if (propsReply.arguments().isEmpty()) {
        qWarning() << "GetAll returned an empty reply for:" << unitName;
        return UnitWaitResult::Error;
    }

    const QVariantMap props = qdbus_cast<QVariantMap>(propsReply.arguments().at(0));
    if (!props.contains(QStringLiteral("ActiveState"))) {
        qWarning() << "unit properties missing ActiveState for:" << unitName;
        return UnitWaitResult::Error;
    }

    const QString activeState = props.value(QStringLiteral("ActiveState")).toString();
    quint32 jobId = 0;
    const QVariant jobVariant = props.value(QStringLiteral("Job"));
    if (jobVariant.canConvert<QDBusArgument>()) {
        const QDBusArgument arg = jobVariant.value<QDBusArgument>();
        QDBusObjectPath jobPath;
        arg.beginStructure();
        arg >> jobId >> jobPath;
        arg.endStructure();
    }

    if (jobId == 0 && (activeState == QStringLiteral("inactive") || activeState == QStringLiteral("failed")))
        return UnitWaitResult::Settled;

    if (blockingSummary)
        *blockingSummary = QStringLiteral("%1 (state=%2, job=%3)").arg(unitName, activeState).arg(jobId);
    return UnitWaitResult::Busy;
}

SessionLeader::UnitWaitResult SessionLeader::checkUnitsSettled(const QDBusConnection &bus,
                                                               const QStringList &units,
                                                               const QElapsedTimer &elapsed,
                                                               QString *lastBlocking) const
{
    for (const QString &unit : units) {
        QString summary;
        const UnitWaitResult result = queryUnitState(bus, unit, &summary);
        if (result == UnitWaitResult::Settled)
            continue;
        if (result == UnitWaitResult::Disconnected || m_busDisconnected || !bus.isConnected())
            return UnitWaitResult::Disconnected;
        if (result == UnitWaitResult::Error)
            return UnitWaitResult::Error;
        if (summary != *lastBlocking) {
            qInfo() << "waiting for previous session unit to finish:" << summary
                    << "elapsed(ms):" << elapsed.elapsed();
            *lastBlocking = summary;
        }
        return UnitWaitResult::Busy;
    }
    return (m_busDisconnected || !bus.isConnected()) ? UnitWaitResult::Disconnected : UnitWaitResult::Settled;
}

QDBusError SessionLeader::startSystemdUnit(org::freedesktop::systemd1::Manager &systemd1,
                                           const QString &unitName,
                                           const QString &jobMode) const
{
    QDBusPendingReply<QDBusObjectPath> reply = systemd1.StartUnit(unitName, jobMode);
    reply.waitForFinished();
    if (reply.isError()) {
        qWarning() << "start systemd unit failed:" << unitName
                   << "job mode:" << jobMode
                   << "error name:" << reply.error().name()
                   << "error message:" << reply.error().message();
        return reply.error();
    }
    qInfo() << "success to start systemd unit:" << unitName << ", job path:" << reply.value().path();
    return {};
}

bool SessionLeader::start()
{
    QElapsedTimer elapsed;
    elapsed.start();

    int connectionSeq = 0;
    QString lastBlocking;

    while (remainingTimeMs(elapsed, StartupTimeoutMs) > 0) {
        const QString connName = QStringLiteral("dde-session-startup-%1").arg(++connectionSeq);
        bool started = false;
        bool needReconnect = false;

        {
            const auto disconnectBus = qScopeGuard([&connName] {
                QDBusConnection::disconnectFromBus(connName);
            });
            QDBusConnection bus = QDBusConnection::connectToBus(QDBusConnection::SessionBus, connName);
            if (!bus.isConnected()) {
                qInfo() << "session bus unavailable while starting desktop session; retrying";
                needReconnect = true;
            } else {
                m_stateChanged = false;
                m_busDisconnected = false;
                auto systemd1 = createSystemdManager(bus);
                connectSystemdSignals(bus, *systemd1);

                bool subscribed = false;
                const auto unsubscribe = qScopeGuard([&] {
                    if (subscribed && bus.isConnected())
                        systemd1->Unsubscribe();
                });

                QDBusPendingReply<> subReply = systemd1->Subscribe();
                subReply.waitForFinished();
                if (subReply.isError()) {
                    if (isDisconnectError(bus, subReply.error().name()) || m_busDisconnected) {
                        qInfo() << "session bus disconnected during systemd Subscribe; reconnecting";
                        needReconnect = true;
                    } else {
                        qWarning() << "failed to subscribe to systemd jobs:" << subReply.error();
                        return false;
                    }
                } else {
                    subscribed = true;

                    while (remainingTimeMs(elapsed, StartupTimeoutMs) > 0) {
                        m_stateChanged = false;

                        const UnitWaitResult result = checkUnitsSettled(bus, teardownUnits(), elapsed, &lastBlocking);
                        if (result == UnitWaitResult::Error)
                            return false;
                        if (result == UnitWaitResult::Disconnected) {
                            qInfo() << "session bus disconnected while querying previous session units; reconnecting";
                            needReconnect = true;
                            break;
                        }
                        if (result == UnitWaitResult::Busy) {
                            waitWithTimeout(remainingTimeMs(elapsed, StartupTimeoutMs));
                            if (m_busDisconnected || !bus.isConnected()) {
                                qInfo() << "session bus disconnected during teardown wait; reconnecting";
                                needReconnect = true;
                                break;
                            }
                            continue;
                        }

                        lastBlocking.clear();

                        // Previous session units, ExecStopPost cleanup, and exit tasks have
                        // finished. Publish the activation environment and start dde-session.target
                        // on this live subscribed connection before touching sessionBus().
                        EnvironmentsManager().init(bus);
                        if (m_busDisconnected || !bus.isConnected()) {
                            qInfo() << "session bus disconnected while initializing environment; reconnecting";
                            needReconnect = true;
                            break;
                        }

                        const QDBusError error = startSystemdUnit(*systemd1,
                                                                  QStringLiteral("dde-session.target"),
                                                                  QStringLiteral("replace"));
                        if (!error.isValid()) {
                            started = true;
                            break;
                        }
                        if (isDisconnectError(bus, error.name()) || m_busDisconnected) {
                            qInfo() << "session bus disconnected during StartUnit; reconnecting";
                            needReconnect = true;
                            break;
                        }
                        if (error.name() != QStringLiteral("org.freedesktop.systemd1.TransactionIsDestructive"))
                            return false;

                        qInfo() << "retrying desktop session startup after TransactionIsDestructive, elapsed(ms):"
                                << elapsed.elapsed();
                        waitWithTimeout(remainingTimeMs(elapsed, StartupTimeoutMs));
                        if (m_busDisconnected || !bus.isConnected()) {
                            qInfo() << "session bus disconnected while waiting for conflicting job; reconnecting";
                            needReconnect = true;
                            break;
                        }
                    }
                }
            }
        }

        if (started) {
            m_systemd1 = createSystemdManager(QDBusConnection::sessionBus());
            setupExitWatcher();
            startLeaderFifo();
            return true;
        }

        if (!needReconnect || !pauseBeforeReconnect(elapsed, StartupTimeoutMs))
            break;
    }

    qWarning() << "desktop startup timed out waiting for previous session cleanup";
    return false;
}

void SessionLeader::setupExitWatcher()
{
    m_sessionWatcher = new QDBusServiceWatcher(
        QStringLiteral("org.deepin.dde.Session1"),
        QDBusConnection::sessionBus(),
        QDBusServiceWatcher::WatchForUnregistration,
        this);
    connect(m_sessionWatcher, &QDBusServiceWatcher::serviceUnregistered,
            this, &SessionLeader::onSessionServiceUnregistered);
}

void SessionLeader::onSessionServiceUnregistered()
{
    qInfo() << "dde session exit";
    if (m_systemd1)
        startSystemdUnit(*m_systemd1, QStringLiteral("dde-session-exit-task.service"), QStringLiteral("replace"));
    terminateCurrentLoginSession();
    qApp->quit();
}

void SessionLeader::startLeaderFifo()
{
    const pid_t curPid = getpid();
    m_fifo = std::make_shared<Fifo>();
    const std::shared_ptr<Fifo> fifo = m_fifo;
    QThreadPool::globalInstance()->start([curPid, fifo]() {
        qInfo() << "leader pipe thread id: " << QThread::currentThreadId() << ", pid: " << curPid;
        fifo->OpenWrite();
        fifo->Write(QString::number(curPid));
    });
}
