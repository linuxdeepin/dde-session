// SPDX-FileCopyrightText: 2021-2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef ENVIRONMENTS_MANAGER_H
#define ENVIRONMENTS_MANAGER_H

#include <QDBusConnection>
#include <QMap>
/**
 * @brief The environments_manager class
 * @brief 自动处理应用运行时的环境变量，DBus环境变量，systemd的用户环境变量等
 */
class EnvironmentsManager
{
public:
    explicit EnvironmentsManager();

    void init(const QDBusConnection &bus = QDBusConnection::sessionBus());

private:
    void createGeneralEnvironments();
    void createDBusEnvironments();

    bool unsetEnv(const QString &env, const QDBusConnection &bus);

private:
    QMap<QString, QString> m_envMap;
};

#endif // ENVIRONMENTS_MANAGER_H
