// SPDX-FileCopyrightText: Estonian Information System Authority
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <QtCore/QObject>
#include <QtCore/QStringList>

#include <functional>
#include <memory>

class QLockFile;
class QNetworkAccessManager;
class QNetworkReply;
class QNetworkRequest;

class Common
{
public:
	static QString applicationOs();
	static QStringList drivers();
	/// Returns nullptr when the arguments were sent to a running instance, otherwise a lock file that is
	/// not locked when this process has to run on its own and must not start the local server.
	static std::unique_ptr<QLockFile> acquireInstanceLock(const QStringList &args);
	static bool startLocalServer(QObject *parent, std::function<void (const QStringList&)> f);
	static QNetworkReply *limitedGet(QNetworkAccessManager *manager, const QNetworkRequest &request, qint64 maxSize);
};
