// SPDX-FileCopyrightText: Estonian Information System Authority
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "Common.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QCryptographicHash>
#include <QtCore/QDataStream>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QLockFile>
#include <QtCore/QOperatingSystemVersion>
#include <QtCore/QSettings>
#include <QtCore/QStandardPaths>
#include <QtCore/QTimer>
#include <QtNetwork/QLocalServer>
#include <QtNetwork/QLocalSocket>
#include <QtNetwork/QNetworkAccessManager>
#include <QtNetwork/QNetworkReply>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#include <Regstr.h>
#include <Setupapi.h>

using namespace Qt::StringLiterals;
#elifdef Q_OS_MACOS
#include <PCSC/wintypes.h>
#include <PCSC/winscard.h>
#include <arpa/inet.h>
#include <unistd.h>
#else
#include <wintypes.h>
#include <winscard.h>
#include <arpa/inet.h>
#include <unistd.h>
#endif

QString Common::applicationOs()
{
#ifdef Q_OS_MACOS
	const auto version = QOperatingSystemVersion::current();
	return QLatin1String("%1 %2.%3.%4 (%5/%6)")
		.arg(version.name())
		.arg(version.majorVersion())
		.arg(version.minorVersion())
		.arg(version.microVersion())
		.arg(QSysInfo::buildCpuArchitecture())
		.arg(QSysInfo::currentCpuArchitecture());
#elifdef Q_OS_WIN
	QString product = QSysInfo::productType();
	product[0] = product[0].toUpper();
	QString version = QSysInfo::productVersion();
	version.replace(QLatin1String("server"), QLatin1String("Server "));
	QSettings s(R"(HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Control\Session Manager\Environment)"_L1, QSettings::Registry64Format);
	return QStringLiteral("%1 %2 %3 (%4/%5)")
		.arg(product)
		.arg(version)
		.arg(QOperatingSystemVersion::current().microVersion())
		.arg(QSysInfo::buildCpuArchitecture())
		.arg(s.value("PROCESSOR_ARCHITECTURE"_L1, QSysInfo::currentCpuArchitecture()).toString());
#else
	return QStringLiteral("%1 (%2/%3)").arg(
		QSysInfo::prettyProductName(),
		QSysInfo::buildCpuArchitecture(),
		QSysInfo::currentCpuArchitecture());
#endif
}

QStringList Common::drivers()
{
	QStringList list;
#ifdef Q_OS_WIN
	static const GUID guid {0x50dd5230L, 0xba8a, 0x11d1, 0xbf, 0x5d, 0x00, 0x00, 0xf8, 0x05, 0xf5, 0x30}; // SmartCardReader
	HDEVINFO h = SetupDiGetClassDevs(&guid, nullptr, 0, DIGCF_PRESENT);
	if(!h)
		return list;

	SP_DEVINFO_DATA info { sizeof(SP_DEVINFO_DATA) };
	DWORD size = 0;
	WCHAR data[1024];
	for(DWORD i = 0; SetupDiEnumDeviceInfo(h, i, &info); ++i)
	{
		DWORD conf = 0;
		SetupDiGetDeviceRegistryPropertyW(h, &info,
			SPDRP_CONFIGFLAGS, nullptr, LPBYTE(&conf), sizeof(conf), &size);
		if(conf & CONFIGFLAG_DISABLED)
			continue;

		SetupDiGetDeviceRegistryPropertyW(h, &info,
			SPDRP_DEVICEDESC, nullptr, LPBYTE(data), sizeof(data), &size);
		QString name = QString::fromWCharArray(data);

		SetupDiGetDeviceRegistryPropertyW(h, &info,
			SPDRP_HARDWAREID, nullptr, LPBYTE(data), sizeof(data), &size);

		list.append(QStringLiteral("%1 (%2)").arg(name, QString::fromWCharArray(data)));
	}
	SetupDiDestroyDeviceInfoList(h);
#else
	SCARDCONTEXT context{};
	SCardEstablishContext(DWORD(SCARD_SCOPE_USER), nullptr, nullptr, &context);
	if(!context)
		return list;
	DWORD size{};
	if(SCardListReaders(context, nullptr, nullptr, &size) != SCARD_S_SUCCESS || !size)
		return list;
	QByteArray data(int(size), 0);
	if(SCardListReaders(context, nullptr, data.data(), &size) != SCARD_S_SUCCESS)
		data.clear();
	SCardReleaseContext(context);
	for(const char *name = data.data(); *name; name += std::char_traits<char>::length(name) + 1)
		list.append(QString::fromLatin1(name));
#endif
	return list;
}

static QString instanceName()
{
	QString id = QCoreApplication::applicationFilePath();
#ifdef Q_OS_WIN
	id = id.toLower();
#endif
	const QByteArray hash = QCryptographicHash::hash(id.toUtf8(), QCryptographicHash::Sha1).toHex().left(8);
	QString name = QStringLiteral("%1-%2").arg(QCoreApplication::applicationName(), QString::fromLatin1(hash));
#ifdef Q_OS_WIN
	DWORD sessionId = 0;
	ProcessIdToSessionId(GetCurrentProcessId(), &sessionId);
	name += u'-' + QString::number(sessionId, 16);
#else
	name += u'-' + QString::number(uint(::getuid()), 16);
#endif
	return name;
}

static QString tempDir()
{
#ifdef Q_OS_WIN
	return QDir::tempPath();
#else
	QString path = QDir::tempPath() + u'/' + QString::number(uint(::getuid()));
	QFileInfo info(path);
	if(info.exists())
		return !info.isSymLink() && info.isDir() && info.ownerId() == uint(::getuid()) ? path : QString();
	return QDir().mkdir(path) && QFile::setPermissions(path, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner) ?
		path : QString();
#endif
}

static QString runtimePath(const QString &fileName)
{
	QString runtimeDir;
#ifndef Q_OS_WIN
	// Qt maps RuntimeLocation to the home folder on Windows
	runtimeDir = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
#endif
	if(runtimeDir.isEmpty())
		runtimeDir = tempDir();
	// In a shared folder another user could take over the lock file and the socket
	if(runtimeDir.isEmpty())
		return {};
	return runtimeDir + u'/' + fileName;
}

constexpr qint64 maxFrameSize = 1024 * 1024;

static QString serverName()
{
#ifdef Q_OS_WIN
	return instanceName();
#else
	return runtimePath(instanceName());
#endif
}

std::unique_ptr<QLockFile> Common::acquireInstanceLock(const QStringList &args)
{
	const QString lockPath = runtimePath(instanceName() + QStringLiteral("-lockfile"));
	auto lockFile = std::make_unique<QLockFile>(lockPath);
	// Without a private folder run as a separate instance
	if(lockPath.isEmpty() || lockFile->tryLock())
		return lockFile;

	QByteArray message;
	QDataStream ds(&message, QIODevice::WriteOnly);
	ds << args;
	// The running instance rejects larger messages
	if(message.size() > maxFrameSize)
		return lockFile;

	QLocalSocket socket;
	constexpr int timeout = 5000;
	for(int i = 0; i < 2; i++) {
		socket.connectToServer(serverName(), QIODevice::ReadWrite);
		if(socket.waitForConnected(timeout/2))
			break;
		// The running instance may still be starting or already exiting
		if(lockFile->tryLock(500))
			return lockFile;
		if(i)
		{
			qWarning() << "Failed to connect to running instance:" << socket.errorString();
			return lockFile;
		}
	}
	socket.write(message);
	// The running instance may still read the message later and open the files itself
	if(!socket.waitForBytesWritten(timeout) || !socket.waitForReadyRead(timeout) || socket.read(3) != "ack")
		qWarning() << "Running instance did not acknowledge activation message";
	return {};
}

bool Common::startLocalServer(QObject *parent, std::function<void (const QStringList&)> f)
{
	auto *server = new QLocalServer(parent);
	server->setSocketOptions(QLocalServer::UserAccessOption);
	QObject::connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit, server, &QLocalServer::close);
	QObject::connect(server, &QLocalServer::newConnection, parent, [server, parent, f = std::move(f)] {
		while(QLocalSocket *socket = server->nextPendingConnection())
		{
			QObject::connect(socket, &QLocalSocket::disconnected, socket, &QLocalSocket::deleteLater);

			auto *timeout = new QTimer(socket);
			timeout->setSingleShot(true);
			QObject::connect(timeout, &QTimer::timeout, socket, &QLocalSocket::abort);
			timeout->start(5000);

			QObject::connect(socket, &QLocalSocket::readyRead, parent, [socket, f] {
				if(socket->bytesAvailable() > maxFrameSize)
				{
					socket->abort();
					return;
				}
				QDataStream ds(socket);
				ds.startTransaction();
				// QDataStream reserves a QStringList for the received count before reading it
				quint32 count = 0;
				ds >> count;
				if(count > maxFrameSize / sizeof(quint32))
				{
					socket->abort();
					return;
				}
				QStringList args;
				for(quint32 i = 0; i < count && ds.status() == QDataStream::Ok; ++i)
				{
					QString arg;
					ds >> arg;
					args.append(std::move(arg));
				}
				if(!ds.commitTransaction())
					return;
				// One message per connection
				QObject::disconnect(socket, &QLocalSocket::readyRead, nullptr, nullptr);
				socket->write("ack", 3);
				socket->flush();
				socket->disconnectFromServer();
				f(args);
			});
		}
	});
	const QString name = serverName();
	if(name.isEmpty())
		return false;
	if(server->listen(name))
		return true;
#ifndef Q_OS_WIN
	if(server->serverError() == QAbstractSocket::AddressInUseError)
	{
		QFileInfo info(name);
		if(info.isSymLink() || !info.exists() || info.ownerId() != uint(::getuid()))
			return false;
		QLocalServer::removeServer(name);
		return server->listen(name);
	}
#endif
	return false;
}

QNetworkReply *Common::limitedGet(QNetworkAccessManager *manager, const QNetworkRequest &request, qint64 maxSize)
{
	// No read buffer limit: a reply without Content-Length would stall at the limit
	QNetworkReply *reply = manager->get(request);
	QObject::connect(reply, &QNetworkReply::metaDataChanged, reply, [reply, maxSize] {
		if(reply->header(QNetworkRequest::ContentLengthHeader).toLongLong() > maxSize)
			reply->abort();
	});
	QObject::connect(reply, &QNetworkReply::readyRead, reply, [reply, maxSize] {
		if(reply->bytesAvailable() > maxSize)
			reply->abort();
	});
	QObject::connect(reply, &QNetworkReply::downloadProgress, reply, [reply, maxSize](qint64 received, qint64 total) {
		if(received > maxSize || total > maxSize)
			reply->abort();
	});
	return reply;
}
