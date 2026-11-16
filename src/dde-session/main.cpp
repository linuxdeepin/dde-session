// SPDX-FileCopyrightText: 2021 - 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include <QCoreApplication>
#include <QCommandLineParser>
#include <QDebug>
#include <QtConcurrent>

#include <DLog>

#include "session1adaptor.h"
#include "sessionmanager1adaptor.h"
#include "wmswitcher1adaptor.h"
#include "utils/fifo.h"
#include "impl/sessionmanager.h"
#include "impl/wmswitcher.h"
#include "othersmanager.h"
#include "securityloaderhelper.h"
#include "sessionleader.h"

DCORE_USE_NAMESPACE

int main(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);
    app.setOrganizationName("deepin");
    app.setApplicationName("dde-session");

    QCommandLineParser parser;
    parser.setApplicationDescription("dde-session");
    parser.addHelpOption();
    parser.addVersionOption();

    QCommandLineOption systemd(QStringList{"d", "systemd-service", "wait for systemd services"});
    QCommandLineOption fd1(QStringLiteral("fd1"), QStringLiteral("security loader request pipe"), QStringLiteral("fd"));
    QCommandLineOption fd2(QStringLiteral("fd2"), QStringLiteral("security loader response pipe"), QStringLiteral("fd"));
    parser.addOption(systemd);
    parser.addOption(fd1);
    parser.addOption(fd2);
    parser.process(app);

    DLogManager::registerJournalAppender();

    if (!parser.isSet(systemd)) {
        DLogManager::registerConsoleAppender();
        DLogManager::registerFileAppender();

        qInfo() << "start dm service:" << QStringLiteral("dde-session.target");
        SessionLeader leader;
        if (!leader.start()) {
            qWarning() << "desktop startup failed; exiting login session";
            return EXIT_FAILURE;
        }
        // We started the unit, open <dbus> and sleep forever.
        return app.exec();
    }

    /* ---systemd-service--- */
    QString securityLoaderError;
    const SecurityLoaderInfo loaderInfo = parseSecurityLoaderFds(parser.isSet(fd1), parser.value(fd1),
                                                                 parser.isSet(fd2), parser.value(fd2),
                                                                 &securityLoaderError);
    const QString systemBusUniqueName = systemBusConnection().baseService();
    if (loaderInfo.loaded && !authorizePowerCaller(loaderInfo, systemBusUniqueName, &securityLoaderError)) {
        qCritical() << "Security loader handshake failed:" << securityLoaderError;
        return EXIT_FAILURE;
    }

    auto* session = new Session(&app);
    new Session1Adaptor(session);
    QDBusConnection::sessionBus().registerService("org.deepin.dde.Session1");
    QDBusConnection::sessionBus().registerObject("/org/deepin/dde/Session1", "org.deepin.dde.Session1", session);

    SessionManager::instance()->init();
    new SessionManager1Adaptor(SessionManager::instance());
    QDBusConnection::sessionBus().registerService("org.deepin.dde.SessionManager1");
    QDBusConnection::sessionBus().registerObject("/org/deepin/dde/SessionManager1", "org.deepin.dde.SessionManager1", SessionManager::instance());

    auto *wmSwitcher = new WMSwitcher(&app);
    new WMSwitcher1Adaptor(wmSwitcher);
    QDBusConnection::sessionBus().registerService("org.deepin.dde.WMSwitcher1");
    QDBusConnection::sessionBus().registerObject("/org/deepin/dde/WMSwitcher1", wmSwitcher);

    // TODO 这部分都是一次性运行，可以拆分成不同的oneshot服务
    QThreadPool::globalInstance()->start([] {
        OthersManager().init();
    });

    QThreadPool::globalInstance()->start([&session]() {
        qInfo()<< "systemd service pipe thread id: " << QThread::currentThreadId();
        Fifo *fifo = new Fifo();
        fifo->OpenRead();
        qInfo() << "pipe open read finish";
        QString CurSessionPid;
        int len = 0;
        while ((len = fifo->Read(CurSessionPid)) > 0) {
            bool ok;
            int pid = CurSessionPid.toInt(&ok);
            qInfo() << "dde-session pid: " << CurSessionPid;
            if (ok && pid > 0) {
                QMetaObject::invokeMethod(session, [session, pid]() {
                    session->setSessionPid(pid);
                    session->setSessionPath();
                }, Qt::QueuedConnection);
            }
        }
        delete fifo;
        qInfo() << "pipe read finish, app exit.";
        QMetaObject::invokeMethod(qApp, &QCoreApplication::quit, Qt::QueuedConnection);
    });

    return app.exec();
}
