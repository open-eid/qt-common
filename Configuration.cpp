// SPDX-FileCopyrightText: Estonian Information System Authority
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "Configuration.h"

#include "Common.h"
#include <QtCore/QCoreApplication>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QSaveFile>
#include <QtCore/QSettings>
#include <QtCore/QStandardPaths>
#include <QtCore/QVersionNumber>
#include <QtNetwork/QNetworkAccessManager>
#include <QtNetwork/QNetworkReply>
#include <QtNetwork/QNetworkRequest>

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>

namespace {
	constexpr qint64 MAX_REPLY_SIZE = 1024 * 1024;
}

template<auto D>
struct free_deleter
{
	template<typename T>
	constexpr void operator()(T *t) const noexcept { D(t); }
};

static QVariant headerValue(const QJsonObject &obj, QLatin1String key) {
	return obj.value(QLatin1String("META-INF")).toObject().value(key);
}

static QJsonObject toObject(const QByteArray &data) {
	return QJsonDocument::fromJson(data).object();
}

static QByteArray readFile(const QString &file) {
	if(QFile f(file); f.open(QFile::ReadOnly))
		return f.readAll();
	qWarning() << "Failed to read file" << file;
	return {};
}

class Configuration::Private
{
public:
	void initCache(bool clear);
	QNetworkReply *limitedGet(const QNetworkRequest &req);
	void setData(const QByteArray &data, const QByteArray &signature);
	bool validate(const QByteArray &data, const QByteArray &signature) const;
#ifdef LAST_CHECK_DAYS
	void markChecked();
#endif

#ifndef NO_CACHE
	QString cache = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + "/";
#endif
	QByteArray data, signature;
	QJsonObject dataobject;
	QUrl eccurl, url = QUrl(QStringLiteral(CONFIG_URL));
	std::unique_ptr<EVP_PKEY,free_deleter<EVP_PKEY_free>> publicKey;
	QNetworkRequest req;
	QNetworkAccessManager *net = nullptr;
#ifdef LAST_CHECK_DAYS
	QSettings s;
#endif
};

void Configuration::Private::initCache([[maybe_unused]] bool clear)
{
#ifndef NO_CACHE
	auto readAll = [clear, this](const QUrl &url, const QString &copy) -> QByteArray {
		QFile f(cache + url.fileName());
		if(clear && f.exists())
			f.remove();
		if(!f.exists())
		{
			QFile::copy(copy, f.fileName());
			f.setPermissions(QFile::ReadOwner|QFile::WriteOwner|QFile::ReadUser|QFile::ReadGroup|QFile::ReadOther);
		}
		return f.open(QFile::ReadOnly) ? f.readAll() : QByteArray();
	};
	setData(readAll(url, QStringLiteral(":/config.json")),
			readAll(eccurl, QStringLiteral(":/config.ecc")));
#else
	setData(readFile(QStringLiteral(":/config.json")),
			readFile(QStringLiteral(":/config.ecc")));
#endif
}

QNetworkReply *Configuration::Private::limitedGet(const QNetworkRequest &req)
{
	auto *reply = net->get(req);
	reply->setReadBufferSize(MAX_REPLY_SIZE + 1);
	QObject::connect(reply, &QNetworkReply::metaDataChanged, reply, [reply] {
		if(reply->header(QNetworkRequest::ContentLengthHeader).toLongLong() > MAX_REPLY_SIZE)
			reply->abort();
	});
	QObject::connect(reply, &QNetworkReply::readyRead, reply, [reply] {
		if(reply->bytesAvailable() > MAX_REPLY_SIZE)
			reply->abort();
	});
	QObject::connect(reply, &QNetworkReply::downloadProgress, reply, [reply](qint64 received, qint64 total) {
		if(received > MAX_REPLY_SIZE || total > MAX_REPLY_SIZE)
			reply->abort();
	});
	return reply;
}

void Configuration::Private::setData(const QByteArray &_data, const QByteArray &_signature)
{
	data = _data;
	signature = _signature;
	dataobject = toObject(data);
	QSettings system(QSettings::SystemScope);
	for(const QString &key: system.childKeys())
	{
		if(!dataobject.contains(key))
			continue;
		QVariant value = system.value(key);
		switch(value.typeId())
		{
		case QMetaType::QString:
			dataobject[key] = QJsonValue(value.toString()); break;
		case QMetaType::QStringList:
			dataobject[key] = QJsonValue(QJsonArray::fromStringList(value.toStringList())); break;
		default: break;
		}
	}
}

#ifdef LAST_CHECK_DAYS
// Only a successful check counts, so a failed one is retried on the next start
void Configuration::Private::markChecked()
{
	s.setValue(QStringLiteral("LastCheck"), QDate::currentDate().toString(QStringLiteral("yyyyMMdd")));
	s.setValue(QStringLiteral("LastVersion"), QCoreApplication::applicationVersion());
}
#endif

bool Configuration::Private::validate(const QByteArray &data, const QByteArray &signature) const
{
	if(!publicKey || data.isEmpty())
		return false;

	QByteArray sig = QByteArray::fromBase64(signature);
	const EVP_MD *md = [&]{
		switch(EVP_PKEY_bits(publicKey.get()))
		{
		case SHA256_DIGEST_LENGTH * 8: return EVP_sha256();
		case SHA384_DIGEST_LENGTH * 8: return EVP_sha384();
		default: return EVP_sha512();
		}
	}();
	if(std::unique_ptr<EVP_MD_CTX,free_deleter<EVP_MD_CTX_free>> ctx(EVP_MD_CTX_new());
		!ctx ||
		EVP_DigestVerifyInit(ctx.get(), nullptr, md, nullptr, publicKey.get()) < 1 ||
		EVP_DigestVerify(ctx.get(), (const unsigned char*)sig.constData(), size_t(sig.size()),
			(const unsigned char*)data.constData(), size_t(data.size())) < 1)
		return false;

	QString date = headerValue(toObject(data), QLatin1String("DATE")).toString();
	return QDateTime::currentDateTimeUtc() > QDateTime::fromString(date, QStringLiteral("yyyyMMddHHmmss'Z'"));
}



Configuration::Configuration(QObject *parent)
	: QObject(parent)
	, d(new Private)
{
#ifndef NO_CACHE
	QDir().mkpath(d->cache);
#endif
	d->eccurl = QStringLiteral("%1%2.ecc").arg(
		d->url.adjusted(QUrl::RemoveFilename).toString(),
		QFileInfo(d->url.fileName()).baseName());
	d->req.setDecompressedSafetyCheckThreshold(MAX_REPLY_SIZE);
	d->req.setRawHeader("User-Agent", QStringLiteral("%1/%2 (%3) Lang: %4 Devices: %5")
		.arg(QCoreApplication::applicationName(), QCoreApplication::applicationVersion(),
			Common::applicationOs(), QLocale().uiLanguages().first(), Common::drivers().join('/')).toUtf8());
	d->req.setTransferTimeout();
	d->net = new QNetworkAccessManager(this);
	connect(d->net, &QNetworkAccessManager::finished, this, [this](QNetworkReply *reply){
		QScopedPointer<QNetworkReply, QScopedPointerDeleteLater> replyScoped(reply);
		if(reply->error() != QNetworkReply::NoError)
		{
			Q_EMIT finished(false, reply->errorString());
			return;
		}
		// Match the requested URL: after a redirect url() is the final address
		if(reply->request().url() == d->eccurl)
		{
			QByteArray signature = reply->readAll();
			if(d->validate(d->data, signature))
			{
#ifdef LAST_CHECK_DAYS
				d->markChecked();
#endif
				Q_EMIT finished(false, {});
				return;
			}
			qDebug() << "Remote signature does not match, downloading new configuration";
			d->req.setUrl(d->url);
			d->limitedGet(d->req)->setProperty("signature", signature);
		}
		else if(reply->request().url() == d->url)
		{
			QByteArray data = reply->readAll();
			QByteArray signature = reply->property("signature").toByteArray();
			if(!d->validate(data, signature))
			{
				qWarning() << "Remote configuration is invalid";
				Q_EMIT finished(false, tr("The configuration file located on the server cannot be validated."));
				return;
			}

			int newSerial = headerValue(toObject(data), QLatin1String("SERIAL")).toInt();
			int oldSerial = headerValue(object(), QLatin1String("SERIAL")).toInt();
			if(oldSerial > newSerial)
			{
				qWarning() << "Remote serial is smaller than current";
				Q_EMIT finished(false, tr("Your computer's configuration file is later than the server has."));
				return;
			}

			qDebug() << "Writing new configuration";
			d->setData(data, signature);
#ifndef NO_CACHE
			auto writeAll = [this](const QString &fileName, const QByteArray &data) {
				QSaveFile f(d->cache + fileName);
				if(!f.open(QFile::WriteOnly) || f.write(data) != data.size() || !f.commit())
					qWarning() << "Failed to write" << f.fileName() << f.errorString();
			};
			writeAll(d->url.fileName(), d->data);
			writeAll(d->eccurl.fileName(), d->signature);
#endif
#ifdef LAST_CHECK_DAYS
			d->markChecked();
#endif
			Q_EMIT finished(true, {});
		}
	});

	QByteArray key = readFile(QStringLiteral(":/config.ecpub"));
	std::unique_ptr<BIO,free_deleter<BIO_free>> bio(BIO_new_mem_buf(key.constData(), int(key.size())));
	if(!bio)
	{
		qWarning() << "Failed to parse public key";
		return;
	}

	d->publicKey.reset(PEM_read_bio_PUBKEY(bio.get(), nullptr, nullptr, nullptr));
	if(!d->publicKey)
	{
		qWarning() << "Failed to parse public key";
		return;
	}

	d->initCache(false);
	auto readSerials = [this]() -> std::tuple<int, int> {
		int serial = headerValue(object(), QLatin1String("SERIAL")).toInt();
		qDebug() << "Chache configuration serial:" << serial;
		int bundledSerial = headerValue(toObject(readFile(QStringLiteral(":/config.json"))), QLatin1String("SERIAL")).toInt();
		qDebug() << "Bundled configuration serial:" << bundledSerial;
		return {serial, bundledSerial};
	};
	if(!d->validate(d->data, d->signature))
	{
		qWarning() << "Config siganture is invalid, clearing cache";
		update(true);
	}
	else if(auto [serial, bundledSerial] = readSerials(); serial < bundledSerial)
	{
		qWarning() << "Bundled configuration is recent than cache, resetting cache";
		update(true);
	}
#ifdef LAST_CHECK_DAYS
	// Clean computer, scheduled update or DigiDoc4 updated
	else if(QDate lastCheck = QDate::fromString(d->s.value(QStringLiteral("LastCheck")).toString(), QStringLiteral("yyyyMMdd"));
		lastCheck.isNull() || lastCheck < QDate::currentDate().addDays(-LAST_CHECK_DAYS) ||
		QVersionNumber::fromString(d->s.value(QStringLiteral("LastVersion")).toString()) <
		QVersionNumber::fromString(QCoreApplication::applicationVersion()))
		update();
#endif
}

Configuration::~Configuration() = default;

QJsonObject Configuration::object() const
{
	return d->dataobject;
}

QJsonObject Configuration::rawObject() const
{
	return toObject(d->data);
}

void Configuration::update(bool force)
{
	d->initCache(force);
	// Qt picks the proxy in get(), so request once the application has applied its proxy settings
	QMetaObject::invokeMethod(this, [this] {
		d->req.setUrl(d->eccurl);
		d->limitedGet(d->req);
	}, Qt::QueuedConnection);
}
