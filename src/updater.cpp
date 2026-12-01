/*
    SPDX-FileCopyrightText: 2026 Mklipper contributors
    SPDX-License-Identifier: GPL-2.0-or-later
*/
#include "updater.h"

#include "settings.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QProcess>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QSysInfo>
#include <QTemporaryDir>
#include <QUrlQuery>
#include <QVersionNumber>

using namespace Qt::StringLiterals;

#ifndef MKLIPPER_REPO_SLUG
#define MKLIPPER_REPO_SLUG "Castellanoi/Mklipper"
#endif

namespace
{
constexpr auto kDefaultManifestUrl = "https://raw.githubusercontent.com/" MKLIPPER_REPO_SLUG "/main/dist/latest.json";
constexpr auto kDefaultReleasesApiUrl = "https://api.github.com/repos/" MKLIPPER_REPO_SLUG "/releases/latest";
constexpr int kApiTimeoutMs = 25000;
constexpr int kDownloadTimeoutMs = 180000;
constexpr qint64 kMaxApiBytes = 2 * 1024 * 1024;
constexpr qint64 kMaxChecksumBytes = 64 * 1024;
constexpr qint64 kMaxDebBytes = 50 * 1024 * 1024;
constexpr qsizetype kMaxInstallOutputChars = 512 * 1024;

bool isLoopbackHost(const QString &host)
{
    const QString h = host.toLower();
    return h == u"127.0.0.1"_s || h == u"localhost"_s || h == u"::1"_s;
}

bool isTrustedGitHubHost(const QString &host)
{
    const QString h = host.toLower();
    return h == u"github.com"_s
        || h == u"api.github.com"_s
        || h == u"raw.githubusercontent.com"_s
        || h == u"objects.githubusercontent.com"_s
        || h == u"release-assets.githubusercontent.com"_s
        || h == u"codeload.github.com"_s;
}

bool isValidStrictVersion(const QString &ver)
{
    static const QRegularExpression re(QStringLiteral("^[0-9]+(\\.[0-9]+){0,3}$"));
    return re.match(ver).hasMatch();
}

bool isSafeDebAssetName(const QString &name)
{
    static const QRegularExpression re(QStringLiteral("^mklipper_[A-Za-z0-9.+~-]+_[A-Za-z0-9-]+\\.deb$"));
    return re.match(name).hasMatch();
}

bool verifyDebMetadata(const QString &debPath,
                       const QString &expectedArch,
                       const QString &expectedVersion,
                       QString &errorDetails)
{
    auto queryField = [&](const QString &field, QString &valueOut) -> bool {
        QProcess proc;
        proc.start(u"dpkg-deb"_s, {u"--field"_s, debPath, field});
        if (!proc.waitForFinished(5000) || proc.exitStatus() != QProcess::NormalExit || proc.exitCode() != 0) {
            errorDetails = QString::fromUtf8(proc.readAllStandardError()).trimmed();
            return false;
        }
        valueOut = QString::fromUtf8(proc.readAllStandardOutput()).trimmed();
        return true;
    };

    QString pkgName;
    if (!queryField(u"Package"_s, pkgName)) {
        return false;
    }
    if (pkgName != u"mklipper"_s) {
        errorDetails = QStringLiteral("Package=%1").arg(pkgName);
        return false;
    }

    QString pkgArch;
    if (!queryField(u"Architecture"_s, pkgArch)) {
        return false;
    }
    if (pkgArch != expectedArch && pkgArch != u"all"_s) {
        errorDetails = QStringLiteral("Architecture=%1 (expected %2)").arg(pkgArch, expectedArch);
        return false;
    }

    if (!expectedVersion.isEmpty()) {
        QString pkgVer;
        if (!queryField(u"Version"_s, pkgVer)) {
            return false;
        }
        const QString cleanPkgVer = Updater::normalizeVersionString(pkgVer);
        const QString cleanExpVer = Updater::normalizeVersionString(expectedVersion);
        if (cleanPkgVer != cleanExpVer) {
            errorDetails = QStringLiteral("Version=%1 (expected %2)").arg(pkgVer, expectedVersion);
            return false;
        }
    }
    return true;
}

QString userAgentString()
{
    return QStringLiteral("Mklipper/%1 (Linux Mint; Qt6)").arg(Updater::currentVersion());
}
} // namespace

Updater::Updater(QObject *parent)
    : QObject(parent)
    , m_nam(new QNetworkAccessManager(this))
{
    m_nam->setRedirectPolicy(QNetworkRequest::NoLessSafeRedirectPolicy);
}

Updater::~Updater()
{
    if (QNetworkReply *reply = m_activeReply.data()) {
        m_activeReply = nullptr;
        reply->disconnect(this);
        reply->abort();
    }
    cleanupDownload();
}

QString Updater::currentVersion()
{
    return QStringLiteral(MKLIPPER_VERSION);
}

QString Updater::systemArchitecture()
{
    static QString cachedArch;
    if (!cachedArch.isEmpty()) {
        return cachedArch;
    }

    QProcess proc;
    proc.start(u"dpkg"_s, {u"--print-architecture"_s});
    if (proc.waitForFinished(3000) && proc.exitCode() == 0) {
        const QString out = QString::fromUtf8(proc.readAllStandardOutput()).trimmed();
        if (!out.isEmpty()) {
            cachedArch = out;
            return cachedArch;
        }
    }

    const QString cpu = QSysInfo::currentCpuArchitecture();
    if (cpu == u"x86_64"_s) {
        cachedArch = u"amd64"_s;
    } else if (cpu == u"arm64"_s || cpu == u"aarch64"_s) {
        cachedArch = u"arm64"_s;
    } else if (cpu == u"i386"_s) {
        cachedArch = u"i386"_s;
    } else if (cpu == u"arm"_s) {
        cachedArch = u"armhf"_s;
    } else {
        cachedArch = cpu;
    }
    return cachedArch;
}

QString Updater::normalizeVersionString(const QString &rawTag)
{
    QString v = rawTag.trimmed();
    if (v.startsWith(QLatin1Char('v'), Qt::CaseInsensitive)) {
        v.remove(0, 1);
    }
    // Strip build metadata (+...) and pre-release suffix (-...) for QVersionNumber comparison
    const int plusIdx = v.indexOf(QLatin1Char('+'));
    if (plusIdx >= 0) {
        v.truncate(plusIdx);
    }
    const int dashIdx = v.indexOf(QLatin1Char('-'));
    if (dashIdx >= 0) {
        v.truncate(dashIdx);
    }
    return v.trimmed();
}

bool Updater::isNewerVersion(const QString &candidate, const QString &current)
{
    const QString cleanCand = normalizeVersionString(candidate);
    const QString cleanCur = normalizeVersionString(current);
    if (!isValidStrictVersion(cleanCand) || !isValidStrictVersion(cleanCur)) {
        return false;
    }
    const QVersionNumber vCand = QVersionNumber::fromString(cleanCand);
    const QVersionNumber vCur = QVersionNumber::fromString(cleanCur);
    if (vCand.isNull() || vCur.isNull()) {
        return false;
    }
    return QVersionNumber::compare(vCand, vCur) > 0;
}

QString Updater::parseSha256ForFile(const QByteArray &checksumContent, const QString &fileName)
{
    static const QRegularExpression reHashAndFile(
        QStringLiteral(R"(^\s*([0-9a-fA-F]{64})\s+[*]?(.+?)\s*$)"));
    static const QRegularExpression reBareHash(
        QStringLiteral(R"(^\s*([0-9a-fA-F]{64})\s*$)"));

    const QString baseTarget = QFileInfo(fileName).fileName();
    const QString text = QString::fromUtf8(checksumContent);
    const QStringList lines = text.split(QLatin1Char('\n'), Qt::SkipEmptyParts);

    for (const QString &line : lines) {
        const auto m = reHashAndFile.match(line);
        if (m.hasMatch()) {
            const QString listedName = QFileInfo(m.captured(2).trimmed()).fileName();
            if (listedName == baseTarget) {
                return m.captured(1).toLower();
            }
        }
    }

    // Support single-line bare hash files (e.g. mklipper_1.1.0_amd64.deb.sha256)
    if (lines.size() == 1) {
        const auto m = reBareHash.match(lines.first());
        if (m.hasMatch()) {
            return m.captured(1).toLower();
        }
    }

    return {};
}

void Updater::setState(State newState)
{
    if (m_state != newState) {
        m_state = newState;
        Q_EMIT stateChanged(m_state);
    }
}

QUrl Updater::manifestUrl(bool bustCache) const
{
    QUrl url(QString::fromLatin1(kDefaultManifestUrl));
    if (bustCache) {
        QUrlQuery q;
        q.addQueryItem(u"_t"_s, QString::number(QDateTime::currentSecsSinceEpoch()));
        url.setQuery(q);
    }
    return url;
}

QUrl Updater::releasesApiUrl() const
{
    return QUrl(QString::fromLatin1(kDefaultReleasesApiUrl));
}

bool Updater::isAllowedUrl(const QUrl &url)
{
    if (!url.isValid() || url.host().isEmpty()) {
        return false;
    }
    const QString scheme = url.scheme().toLower();
    if (scheme == u"https"_s && isTrustedGitHubHost(url.host())) {
        return true;
    }
    // Allow loopback only when MKLIPPER_UPDATE_URL is explicitly set for local testing
    if ((scheme == u"http"_s || scheme == u"https"_s)
        && qEnvironmentVariableIsSet("MKLIPPER_UPDATE_URL")
        && isLoopbackHost(url.host())) {
        return true;
    }
    return false;
}

void Updater::checkForUpdates(bool userInitiated)
{
    if (isBusy()) {
        return;
    }

    m_userInitiatedCheck = userInitiated;
    m_primaryCheckError.clear();
    m_primarySucceeded = false;

    const QByteArray overrideEnv = qgetenv("MKLIPPER_UPDATE_URL").trimmed();
    if (!overrideEnv.isEmpty()) {
        const QUrl customUrl = QUrl::fromUserInput(QString::fromUtf8(overrideEnv));
        if (!isAllowedUrl(customUrl)) {
            Q_EMIT checkFailed(tr("La URL de actualización configurada no es válida o no usa HTTPS."), userInitiated);
            return;
        }
        setState(State::Checking);
        Q_EMIT statusMessage(tr("Buscando actualizaciones…"));
        startCheckRequest(customUrl, CheckSource::CustomOverride);
        return;
    }

    setState(State::Checking);
    Q_EMIT statusMessage(tr("Buscando actualizaciones…"));
    startCheckRequest(manifestUrl(userInitiated), CheckSource::Manifest);
}

void Updater::startCheckRequest(const QUrl &url, CheckSource source)
{
    m_checkSource = source;

    QNetworkRequest req(url);
    req.setAttribute(QNetworkRequest::CacheLoadControlAttribute, QNetworkRequest::AlwaysNetwork);
    req.setRawHeader("User-Agent", userAgentString().toUtf8());
    req.setRawHeader("Cache-Control", "no-cache");
    if (source == CheckSource::GitHubReleases) {
        req.setRawHeader("Accept", "application/vnd.github+json");
    } else {
        req.setRawHeader("Accept", "application/json");
    }
    req.setTransferTimeout(kApiTimeoutMs);

    QNetworkReply *reply = m_nam->get(req);
    m_activeReply = reply;
    m_redirectBlocked = false;
    connect(reply, &QNetworkReply::redirected, this, [this, reply](const QUrl &target) {
        if (!isAllowedUrl(target)) {
            m_redirectBlocked = true;
            reply->abort();
        }
    });
    connect(reply, &QNetworkReply::finished, this, &Updater::onCheckReplyFinished);
}

bool Updater::parseReleaseJson(const QJsonObject &obj, ReleaseInfo &outInfo)
{
    QString tagName = obj.value(u"tag_name"_s).toString().trimmed();
    QString version = normalizeVersionString(tagName);
    if (version.isEmpty()) {
        version = normalizeVersionString(obj.value(u"version"_s).toString().trimmed());
        if (tagName.isEmpty() && !version.isEmpty()) {
            tagName = u"v"_s + version;
        }
    }
    if (version.isEmpty() || !isValidStrictVersion(version)) {
        return false;
    }

    ReleaseInfo info;
    info.tagName = tagName;
    info.version = version;
    info.title = obj.value(u"name"_s).toString().trimmed();
    if (info.title.isEmpty()) {
        info.title = QStringLiteral("Mklipper %1").arg(tagName);
    }
    info.releaseNotes = obj.value(u"body"_s).toString().trimmed();
    if (info.releaseNotes.isEmpty()) {
        info.releaseNotes = obj.value(u"notes"_s).toString().trimmed();
    }
    const QUrl parsedHtmlUrl(obj.value(u"html_url"_s).toString().trimmed());
    if (isAllowedUrl(parsedHtmlUrl)) {
        info.htmlUrl = parsedHtmlUrl;
    }
    info.architecture = systemArchitecture();

    const QString preferredSuffix = QStringLiteral("_%1.deb").arg(info.architecture);
    const QString allSuffix = u"_all.deb"_s;
    static const QRegularExpression reSha256(QStringLiteral("^[0-9a-fA-F]{64}$"));

    const QJsonArray assets = obj.value(u"assets"_s).toArray();
    for (const QJsonValue &val : assets) {
        const QJsonObject asset = val.toObject();
        const QString name = QFileInfo(asset.value(u"name"_s).toString().trimmed()).fileName();
        QString urlStr = asset.value(u"browser_download_url"_s).toString().trimmed();
        if (urlStr.isEmpty()) {
            urlStr = asset.value(u"url"_s).toString().trimmed();
        }
        const QUrl downloadUrl(urlStr);
        if (!isAllowedUrl(downloadUrl) || !isSafeDebAssetName(name)) {
            continue;
        }

        const QString assetArch = asset.value(u"architecture"_s).toString().trimmed();
        const bool exactArch = (!assetArch.isEmpty() && assetArch.compare(info.architecture, Qt::CaseInsensitive) == 0)
            || name.endsWith(preferredSuffix, Qt::CaseInsensitive);
        const bool allArch = (!assetArch.isEmpty() && assetArch.compare(u"all"_s, Qt::CaseInsensitive) == 0)
            || name.endsWith(allSuffix, Qt::CaseInsensitive);

        if (exactArch || (!info.hasDebAsset() && allArch)) {
            info.assetName = name;
            info.assetUrl = downloadUrl;
            info.assetSize = asset.value(u"size"_s).toInteger();
            info.expectedSha256.clear();
            const QString inlineSha = asset.value(u"sha256"_s).toString().trimmed();
            if (reSha256.match(inlineSha).hasMatch()) {
                info.expectedSha256 = inlineSha.toLower();
            }
        }
    }

    // Second pass: look for matching SHA-256 checksum asset if no inline hash was provided
    if (info.expectedSha256.isEmpty()) {
        for (const QJsonValue &val : assets) {
            const QJsonObject asset = val.toObject();
            const QString name = QFileInfo(asset.value(u"name"_s).toString().trimmed()).fileName();
            QString urlStr = asset.value(u"browser_download_url"_s).toString().trimmed();
            if (urlStr.isEmpty()) {
                urlStr = asset.value(u"url"_s).toString().trimmed();
            }
            const QUrl downloadUrl(urlStr);
            if (!isAllowedUrl(downloadUrl)) {
                continue;
            }

            const bool isExactSha = !info.assetName.isEmpty()
                && name.compare(info.assetName + u".sha256"_s, Qt::CaseInsensitive) == 0;
            const bool isSumsFile = name.compare(u"SHA256SUMS"_s, Qt::CaseInsensitive) == 0
                || name.compare(u"sha256sums.txt"_s, Qt::CaseInsensitive) == 0;

            if (isExactSha) {
                info.checksumUrl = downloadUrl;
                info.checksumFileName = name;
                break;
            }
            if (isSumsFile && !info.checksumUrl.isValid()) {
                info.checksumUrl = downloadUrl;
                info.checksumFileName = name;
            }
        }
    }

    outInfo = info;
    return true;
}

void Updater::onCheckReplyFinished()
{
    QNetworkReply *reply = qobject_cast<QNetworkReply *>(sender());
    if (!reply) {
        return;
    }
    reply->deleteLater();
    if (m_activeReply == reply) {
        m_activeReply = nullptr;
    }

    const bool userInitiated = m_userInitiatedCheck;
    const CheckSource source = m_checkSource;

    if (m_state != State::Checking) {
        return;
    }

    const int httpStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();

    auto fallbackOrFinish = [&](bool treatAsUpToDate, const QString &errorMsg) {
        if (source == CheckSource::Manifest) {
            if (treatAsUpToDate) {
                m_primarySucceeded = true;
            } else {
                m_primaryCheckError = errorMsg;
            }
            startCheckRequest(releasesApiUrl(), CheckSource::GitHubReleases);
            return;
        }

        setState(State::Idle);
        if (treatAsUpToDate || m_primarySucceeded) {
            m_hasPendingUpdate = false;
            Q_EMIT alreadyUpToDate(currentVersion(), userInitiated);
        } else {
            Q_EMIT checkFailed(errorMsg.isEmpty() ? m_primaryCheckError : errorMsg, userInitiated);
        }
    };

    if (m_redirectBlocked) {
        m_redirectBlocked = false;
        fallbackOrFinish(false, tr("La URL de actualización redirigió a un dominio no permitido."));
        return;
    }

    if (reply->error() == QNetworkReply::OperationCanceledError) {
        setState(State::Idle);
        Q_EMIT cancelled();
        return;
    }

    if (httpStatus == 404) {
        fallbackOrFinish(true, {});
        return;
    }

    if (reply->error() != QNetworkReply::NoError) {
        QString msg;
        if (httpStatus == 403 || httpStatus == 429) {
            msg = tr("Se alcanzó el límite temporal de consultas de GitHub. Intenta de nuevo en unos minutos.");
        } else {
            msg = tr("No se pudo conectar con GitHub para buscar actualizaciones (%1).").arg(reply->errorString());
        }
        fallbackOrFinish(false, msg);
        return;
    }

    if (!isAllowedUrl(reply->url())) {
        fallbackOrFinish(false, tr("La URL de actualización redirigió a un dominio no permitido."));
        return;
    }

    const QByteArray payload = reply->read(kMaxApiBytes + 1);
    if (payload.size() > kMaxApiBytes) {
        fallbackOrFinish(false, tr("Respuesta inválida del servidor de actualizaciones."));
        return;
    }
    QJsonParseError parseErr;
    const QJsonDocument doc = QJsonDocument::fromJson(payload, &parseErr);
    if (parseErr.error != QJsonParseError::NoError || !doc.isObject()) {
        fallbackOrFinish(false, tr("Respuesta inválida del servidor de actualizaciones."));
        return;
    }

    ReleaseInfo info;
    if (!parseReleaseJson(doc.object(), info)) {
        fallbackOrFinish(false, tr("No se encontró un número de versión válido en el último release."));
        return;
    }

    if (!isNewerVersion(info.version, currentVersion())) {
        fallbackOrFinish(true, {});
        return;
    }

    m_latestRelease = info;
    m_hasPendingUpdate = true;
    setState(State::Idle);
    Q_EMIT updateAvailable(info, userInitiated);
}

void Updater::downloadAndInstall(const ReleaseInfo &release)
{
    if (isBusy()) {
        return;
    }

    if (!MklipperSettings::self()->allowInAppUpdateInstall()) {
        Q_EMIT installFailed(
            tr("La instalación integrada de actualizaciones (pkexec) está desactivada en Configuración."),
            tr("Puedes activarla en Configuración → General o actualizar desde el Gestor de actualizaciones de Linux Mint."));
        return;
    }

    if (!release.hasDebAsset() || !isAllowedUrl(release.assetUrl) || !isSafeDebAssetName(release.assetName)) {
        Q_EMIT installFailed(
            tr("No se encontró un paquete .deb compatible con tu arquitectura (%1) en este release.")
                .arg(systemArchitecture()),
            {});
        return;
    }

    static const QRegularExpression reSha256(QStringLiteral("^[0-9a-fA-F]{64}$"));
    const QString inlineSha = release.expectedSha256.trimmed().toLower();
    const bool hasInlineSha = reSha256.match(inlineSha).hasMatch();
    const bool hasChecksumUrl = release.checksumUrl.isValid() && isAllowedUrl(release.checksumUrl);
    if (!hasInlineSha && !hasChecksumUrl) {
        Q_EMIT installFailed(
            tr("No se encontró una suma de verificación SHA-256 para este release; la instalación fue cancelada por seguridad."),
            {});
        return;
    }

    cleanupDownload();
    m_pendingInstall = release;
    m_expectedSha256 = hasInlineSha ? inlineSha : QString();
    m_installOutput.clear();

    setState(State::Downloading);

    if (m_expectedSha256.isEmpty()) {
        Q_EMIT statusMessage(tr("Descargando suma de verificación SHA-256…"));
        QNetworkRequest req(release.checksumUrl);
        req.setAttribute(QNetworkRequest::CacheLoadControlAttribute, QNetworkRequest::AlwaysNetwork);
        req.setRawHeader("User-Agent", userAgentString().toUtf8());
        req.setTransferTimeout(kApiTimeoutMs);

        QNetworkReply *reply = m_nam->get(req);
        m_activeReply = reply;
        m_redirectBlocked = false;
        connect(reply, &QNetworkReply::redirected, this, [this, reply](const QUrl &target) {
            if (!isAllowedUrl(target)) {
                m_redirectBlocked = true;
                reply->abort();
            }
        });
        connect(reply, &QNetworkReply::finished, this, &Updater::onChecksumReplyFinished);
    } else {
        startDebDownload();
    }
}

void Updater::onChecksumReplyFinished()
{
    QNetworkReply *reply = qobject_cast<QNetworkReply *>(sender());
    if (!reply) {
        return;
    }
    reply->deleteLater();
    if (m_activeReply == reply) {
        m_activeReply = nullptr;
    }

    if (m_state != State::Downloading) {
        return;
    }

    if (m_redirectBlocked) {
        cleanupDownload();
        setState(State::Idle);
        Q_EMIT installFailed(tr("La descarga de verificación SHA-256 redirigió a un dominio no permitido."), {});
        return;
    }

    if (reply->error() == QNetworkReply::OperationCanceledError) {
        cleanupDownload();
        setState(State::Idle);
        Q_EMIT cancelled();
        return;
    }

    if (reply->error() != QNetworkReply::NoError) {
        const QString err = reply->errorString();
        cleanupDownload();
        setState(State::Idle);
        Q_EMIT installFailed(tr("No se pudo descargar el archivo de verificación SHA-256."), err);
        return;
    }

    if (!isAllowedUrl(reply->url())) {
        cleanupDownload();
        setState(State::Idle);
        Q_EMIT installFailed(tr("La descarga de verificación SHA-256 redirigió a un dominio no permitido."), {});
        return;
    }

    const QByteArray data = reply->read(kMaxChecksumBytes);
    m_expectedSha256 = parseSha256ForFile(data, m_pendingInstall.assetName);
    if (m_expectedSha256.size() != 64) {
        cleanupDownload();
        setState(State::Idle);
        Q_EMIT installFailed(
            tr("El archivo %1 no contiene una suma SHA-256 válida para %2.")
                .arg(m_pendingInstall.checksumFileName, m_pendingInstall.assetName),
            QString::fromUtf8(data));
        return;
    }

    startDebDownload();
}

void Updater::startDebDownload()
{
    const QString safeName = QFileInfo(m_pendingInstall.assetName).fileName();
    if (!isSafeDebAssetName(safeName)) {
        cleanupDownload();
        setState(State::Idle);
        Q_EMIT installFailed(tr("El nombre del archivo de actualización no es válido."), safeName);
        return;
    }

    m_tempDir = std::make_unique<QTemporaryDir>(QDir::tempPath() + u"/mklipper-update-XXXXXX"_s);
    if (!m_tempDir->isValid()) {
        cleanupDownload();
        setState(State::Idle);
        Q_EMIT installFailed(tr("No se pudo crear un directorio temporal para descargar la actualización."),
                             m_tempDir ? m_tempDir->errorString() : QString());
        return;
    }

    // Ensure _apt user can traverse the temporary directory when apt-get installs the local .deb
    QFile::setPermissions(m_tempDir->path(),
                          QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner
                              | QFileDevice::ReadGroup | QFileDevice::ExeGroup
                              | QFileDevice::ReadOther | QFileDevice::ExeOther);

    m_downloadedDebPath = m_tempDir->filePath(safeName);
    m_downloadedBytes = 0;
    m_downloadSizeExceeded = false;
    m_downloadWriteFailed = false;
    m_redirectBlocked = false;

    m_downloadFile = std::make_unique<QFile>(m_downloadedDebPath);
    if (!m_downloadFile->open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        const QString err = m_downloadFile->errorString();
        cleanupDownload();
        setState(State::Idle);
        Q_EMIT installFailed(tr("No se pudo abrir el archivo temporal para escribir la actualización."), err);
        return;
    }

    Q_EMIT statusMessage(tr("Descargando %1…").arg(safeName));

    QNetworkRequest req(m_pendingInstall.assetUrl);
    req.setRawHeader("User-Agent", userAgentString().toUtf8());
    req.setTransferTimeout(kDownloadTimeoutMs);

    QNetworkReply *reply = m_nam->get(req);
    m_activeReply = reply;

    connect(reply, &QNetworkReply::redirected, this, [this, reply](const QUrl &target) {
        if (!isAllowedUrl(target)) {
            m_redirectBlocked = true;
            reply->abort();
        }
    });
    connect(reply, &QNetworkReply::readyRead, this, &Updater::onDebReadyRead);
    connect(reply, &QNetworkReply::downloadProgress, this, [this](qint64 received, qint64 total) {
        const qint64 effectiveTotal = total > 0 ? total : m_pendingInstall.assetSize;
        Q_EMIT downloadProgress(received, effectiveTotal);
    });
    connect(reply, &QNetworkReply::finished, this, &Updater::onDebReplyFinished);
}

void Updater::onDebReadyRead()
{
    auto *reply = qobject_cast<QNetworkReply *>(sender());
    if (!reply || !m_downloadFile || !m_downloadFile->isOpen()) {
        return;
    }
    const QByteArray chunk = reply->readAll();
    if (chunk.isEmpty()) {
        return;
    }
    m_downloadedBytes += chunk.size();
    if (m_downloadedBytes > kMaxDebBytes) {
        m_downloadSizeExceeded = true;
        reply->abort();
        return;
    }
    if (m_downloadFile->write(chunk) != chunk.size()) {
        m_downloadWriteFailed = true;
        reply->abort();
    }
}

void Updater::onDebReplyFinished()
{
    QNetworkReply *reply = qobject_cast<QNetworkReply *>(sender());
    if (!reply) {
        return;
    }
    reply->deleteLater();
    if (m_activeReply == reply) {
        m_activeReply = nullptr;
    }

    if (m_state != State::Downloading) {
        cleanupDownload();
        return;
    }

    QString writeErr;
    if (m_downloadFile && m_downloadFile->isOpen()) {
        const QByteArray tail = reply->readAll();
        if (!tail.isEmpty() && !m_downloadSizeExceeded && !m_downloadWriteFailed) {
            m_downloadedBytes += tail.size();
            if (m_downloadedBytes > kMaxDebBytes) {
                m_downloadSizeExceeded = true;
            } else if (m_downloadFile->write(tail) != tail.size()) {
                m_downloadWriteFailed = true;
            }
        }
        if (!m_downloadWriteFailed && !m_downloadFile->flush()) {
            m_downloadWriteFailed = true;
        }
        if (m_downloadWriteFailed) {
            writeErr = m_downloadFile->errorString();
        }
        m_downloadFile->close();
    }

    if (m_redirectBlocked) {
        cleanupDownload();
        setState(State::Idle);
        Q_EMIT installFailed(tr("La descarga del paquete redirigió a un dominio no permitido."), {});
        return;
    }

    if (m_downloadSizeExceeded) {
        cleanupDownload();
        setState(State::Idle);
        Q_EMIT installFailed(tr("El paquete descargado excede el tamaño máximo permitido."), {});
        return;
    }

    if (m_downloadWriteFailed) {
        cleanupDownload();
        setState(State::Idle);
        Q_EMIT installFailed(tr("No se pudo abrir el archivo temporal para escribir la actualización."), writeErr);
        return;
    }

    if (reply->error() == QNetworkReply::OperationCanceledError) {
        cleanupDownload();
        setState(State::Idle);
        Q_EMIT cancelled();
        return;
    }

    if (reply->error() != QNetworkReply::NoError) {
        const QString err = reply->errorString();
        cleanupDownload();
        setState(State::Idle);
        Q_EMIT installFailed(tr("Error al descargar el paquete de actualización."), err);
        return;
    }

    if (!isAllowedUrl(reply->url())) {
        cleanupDownload();
        setState(State::Idle);
        Q_EMIT installFailed(tr("La descarga del paquete redirigió a un dominio no permitido."), {});
        return;
    }

    // Make .deb world-readable for _apt
    QFile::setPermissions(m_downloadedDebPath,
                          QFileDevice::ReadOwner | QFileDevice::WriteOwner
                              | QFileDevice::ReadGroup | QFileDevice::ReadOther);

    // Verify Debian ar archive magic header, mandatory SHA-256, and package metadata
    QFile verifyFile(m_downloadedDebPath);
    if (!verifyFile.open(QIODevice::ReadOnly)) {
        const QString err = verifyFile.errorString();
        cleanupDownload();
        setState(State::Idle);
        Q_EMIT installFailed(tr("No se pudo leer el paquete descargado para verificarlo."), err);
        return;
    }

    const QByteArray header = verifyFile.read(8);
    if (header != "!<arch>\n") {
        cleanupDownload();
        setState(State::Idle);
        Q_EMIT installFailed(tr("El archivo descargado no es un paquete Debian (.deb) válido."), {});
        return;
    }

    if (m_expectedSha256.size() != 64) {
        cleanupDownload();
        setState(State::Idle);
        Q_EMIT installFailed(
            tr("No se encontró una suma de verificación SHA-256 para este release; la instalación fue cancelada por seguridad."),
            {});
        return;
    }

    Q_EMIT statusMessage(tr("Verificando integridad (SHA-256)…"));
    verifyFile.seek(0);
    QCryptographicHash hasher(QCryptographicHash::Sha256);
    if (!hasher.addData(&verifyFile)) {
        cleanupDownload();
        setState(State::Idle);
        Q_EMIT installFailed(tr("No se pudo calcular la suma SHA-256 del paquete descargado."), {});
        return;
    }
    const QString actualSha = QString::fromLatin1(hasher.result().toHex()).toLower();
    if (actualSha != m_expectedSha256) {
        cleanupDownload();
        setState(State::Idle);
        Q_EMIT installFailed(
            tr("Error de verificación de integridad: la suma SHA-256 no coincide."),
            tr("Esperada: %1\nObtenida: %2").arg(m_expectedSha256, actualSha));
        return;
    }
    verifyFile.close();

    QString metaErr;
    if (!verifyDebMetadata(m_downloadedDebPath, systemArchitecture(), m_pendingInstall.version, metaErr)) {
        cleanupDownload();
        setState(State::Idle);
        Q_EMIT installFailed(
            tr("El paquete descargado no corresponde a Mklipper para tu arquitectura."),
            metaErr);
        return;
    }

    launchPackageInstall(m_downloadedDebPath);
}

void Updater::launchPackageInstall(const QString &debPath)
{
    const QString pkexec = QStandardPaths::findExecutable(u"pkexec"_s);
    if (pkexec.isEmpty()) {
        cleanupDownload();
        setState(State::Idle);
        Q_EMIT installFailed(
            tr("No se encontró 'pkexec' en el sistema para solicitar permisos de administrador."),
            tr("Puedes instalar el paquete manualmente con: sudo apt install ./%1")
                .arg(m_pendingInstall.assetName));
        return;
    }

    setState(State::Installing);
    Q_EMIT statusMessage(tr("Instalando actualización… Ingresa tu contraseña si el sistema la solicita."));

    auto *proc = new QProcess(this);
    m_installProcess = proc;
    proc->setProcessChannelMode(QProcess::MergedChannels);

    connect(proc, &QProcess::readyReadStandardOutput, this, [this, proc]() {
        if (m_installOutput.size() < kMaxInstallOutputChars) {
            const QString chunk = QString::fromUtf8(proc->readAllStandardOutput());
            m_installOutput.append(chunk.left(kMaxInstallOutputChars - m_installOutput.size()));
        } else {
            proc->readAllStandardOutput();
        }
    });

    connect(proc, &QProcess::errorOccurred, this, [this, proc](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) {
            const QString errStr = proc->errorString();
            if (m_installProcess == proc) {
                m_installProcess = nullptr;
            }
            proc->deleteLater();
            cleanupDownload();
            setState(State::Idle);
            Q_EMIT installFailed(tr("No se pudo iniciar el instalador del sistema (pkexec)."), errStr);
        }
    });

    connect(proc, &QProcess::finished, this, [this, proc](int exitCode, QProcess::ExitStatus exitStatus) {
        m_installOutput.append(QString::fromUtf8(proc->readAllStandardOutput()));
        if (m_installProcess == proc) {
            m_installProcess = nullptr;
        }
        proc->deleteLater();

        const ReleaseInfo completed = m_pendingInstall;
        const QString output = m_installOutput.trimmed();
        cleanupDownload();
        setState(State::Idle);

        if (exitStatus == QProcess::NormalExit && exitCode == 0) {
            m_hasPendingUpdate = false;
            Q_EMIT installSucceeded(completed);
        } else if (exitCode == 126 || exitCode == 127) {
            Q_EMIT cancelled();
        } else {
            Q_EMIT installFailed(
                tr("La instalación del paquete falló (código %1).").arg(exitCode),
                output);
        }
    });

    // Run non-interactive apt-get so dpkg never stalls waiting on conffile prompts
    proc->start(pkexec,
                {u"env"_s,
                 u"DEBIAN_FRONTEND=noninteractive"_s,
                 u"apt-get"_s,
                 u"install"_s,
                 u"-y"_s,
                 u"-o"_s,
                 u"Dpkg::Options::=--force-confdef"_s,
                 u"-o"_s,
                 u"Dpkg::Options::=--force-confold"_s,
                 u"--"_s,
                 debPath});
}

void Updater::cancel()
{
    if (QNetworkReply *reply = m_activeReply.data()) {
        reply->abort();
        return;
    }
    if (QProcess *proc = m_installProcess.data(); proc && proc->state() != QProcess::NotRunning) {
        // Do not abruptly kill apt/dpkg mid-transaction; let it finish safely
        return;
    }
    cleanupDownload();
    setState(State::Idle);
}

void Updater::cleanupDownload()
{
    if (m_downloadFile) {
        if (m_downloadFile->isOpen()) {
            m_downloadFile->close();
        }
        m_downloadFile.reset();
    }
    m_downloadedDebPath.clear();
    m_downloadedBytes = 0;
    m_downloadSizeExceeded = false;
    m_downloadWriteFailed = false;
    m_redirectBlocked = false;
    m_tempDir.reset();
}
