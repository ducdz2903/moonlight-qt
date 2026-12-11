#include "foldersync.h"
#include "clipboardsync.h"
#include "backend/nvcomputer.h"
#include "backend/nvhttp.h"

#include "SDL_compat.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QStandardPaths>
#include <QXmlStreamReader>

#include <functional>
#include <map>
#include <stdexcept>
#include <vector>

#define SYNC_INTERVAL_MS 5000
#define SETTLE_TIME_MS 3000
#define SAME_TIME_TOLERANCE_MS 2000
#define DOWNLOAD_CHUNK_SIZE (4 * 1024 * 1024)
#define UPLOAD_CHUNK_SIZE (1024 * 1024)
#define REQUEST_TIMEOUT_MS 120000
#define TRASH_FOLDER ".moonlight-sync-trash"
#define PARTIAL_SUFFIX ".moonlight-part"
#define MASS_DELETE_MIN_FILES 20

namespace {

struct FileSig
{
    bool exists = false;
    QString path;
    qint64 size = 0;
    qint64 mtime = 0;
};

struct BaseEntry
{
    QString path;
    qint64 localSize = 0;
    qint64 localMtime = 0;
    qint64 remoteSize = 0;
    qint64 remoteMtime = 0;
};

class StopRequested : public std::exception
{
};

bool isIgnoredName(const QString& name)
{
    QString lower = name.toLower();
    return lower == TRASH_FOLDER || lower.endsWith(PARTIAL_SUFFIX) || lower.startsWith("~$") ||
           lower.startsWith(".~lock.") || lower == "thumbs.db" || lower == "desktop.ini" || lower == ".ds_store";
}

bool isIgnoredPath(const QString& relativePath)
{
    for (const QString& component : relativePath.split('/')) {
        if (isIgnoredName(component)) {
            return true;
        }
    }
    return false;
}

QString keyFor(const QString& path)
{
#ifdef Q_OS_WIN32
    return path.toLower();
#else
    return path;
#endif
}

QString hexPath(const QString& path)
{
    return QString::fromLatin1(path.toUtf8().toHex());
}

bool sameSig(const FileSig& sig, qint64 size, qint64 mtime)
{
    return sig.size == size && sig.mtime == mtime;
}

bool looksIdentical(const FileSig& local, const FileSig& remote)
{
    return local.size == remote.size && qAbs(local.mtime - remote.mtime) <= SAME_TIME_TOLERANCE_MS;
}

QString conflictName(const QString& path, const QString& side)
{
    int slash = path.lastIndexOf('/');
    QString dir = slash >= 0 ? path.left(slash + 1) : QString();
    QString name = path.mid(slash + 1);
    int dot = name.lastIndexOf('.');
    QString stem = dot > 0 ? name.left(dot) : name;
    QString ext = dot > 0 ? name.mid(dot) : QString();
    return dir + stem + " (conflict " + side + " " +
           QDateTime::currentDateTime().toString("yyyyMMdd-HHmmss") + ")" + ext;
}

QString formatCount(int count, const char* what)
{
    return QString("%1 %2").arg(count).arg(what);
}

class Syncer
{
public:
    Syncer(NvComputer* computer, const QString& localRoot, std::function<bool()> stopRequested)
        : m_Http(computer),
          m_LocalRoot(QDir::cleanPath(localRoot)),
          m_StopRequested(std::move(stopRequested))
    {
        QString key = computer->uuid + "|" + keyFor(QDir::fromNativeSeparators(m_LocalRoot));
        QString hash = QString::fromLatin1(QCryptographicHash::hash(key.toUtf8(), QCryptographicHash::Sha1).toHex());
        QString dir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + "/foldersync";
        QDir().mkpath(dir);
        m_StatePath = dir + "/" + hash + ".json";
        loadState();
    }

    // Returns false when syncing should stop for the rest of the session
    bool runCycle()
    {
        if (!QFileInfo(m_LocalRoot).isDir()) {
            ClipboardSync::showStreamStatus("Folder sync stopped: " + QDir::toNativeSeparators(m_LocalRoot) +
                                            " doesn't exist", true);
            return false;
        }

        QString rootId;
        qint64 hostNow = 0;
        std::map<QString, FileSig> remote;
        try {
            QString xml = m_Http.openConnectionToString(m_Http.m_BaseUrlHttps, "sync/list", nullptr, REQUEST_TIMEOUT_MS);
            NvHTTP::verifyResponseStatus(xml);
            parseList(xml, rootId, hostNow, remote);
        }
        catch (const GfeHttpResponseException& e) {
            if (e.getStatusCode() == 404) {
                ClipboardSync::showStreamStatus("Folder sync is off on the host. Set Sync Folder in Sunshine's Files settings.", true);
                return false;
            }
            reportError(e.toQString());
            return true;
        }
        catch (const QtNetworkReplyException& e) {
            if (e.getError() == QNetworkReply::ContentNotFoundError) {
                ClipboardSync::showStreamStatus("The host's Sunshine doesn't support folder sync", true);
                return false;
            }
            reportError(e.toQString());
            return true;
        }
        catch (const std::exception& e) {
            reportError(QString::fromUtf8(e.what()));
            return true;
        }

        if (rootId != m_RootId) {
            // The host folder changed, so the saved state no longer applies
            m_RootId = rootId;
            m_Base.clear();
            m_StateDirty = true;
        }

        std::map<QString, FileSig> local = scanLocal();
        qint64 localNow = QDateTime::currentMSecsSinceEpoch();

        std::vector<QString> keys;
        for (const auto& [key, sig] : local) {
            keys.push_back(key);
        }
        for (const auto& [key, sig] : remote) {
            if (!local.count(key)) {
                keys.push_back(key);
            }
        }
        for (const auto& [key, base] : m_Base) {
            if (!local.count(key) && !remote.count(key)) {
                keys.push_back(key);
            }
        }

        // Decide what to do with each file
        std::vector<QString> uploads, downloads, localDeletes, remoteDeletes, conflicts;
        for (const QString& key : keys) {
            FileSig l = local.count(key) ? local[key] : FileSig();
            FileSig r = remote.count(key) ? remote[key] : FileSig();
            auto baseIt = m_Base.find(key);
            bool hasBase = baseIt != m_Base.end();

            // Leave files that are still being written alone for now
            if ((l.exists && localNow - l.mtime < SETTLE_TIME_MS) || (r.exists && hostNow - r.mtime < SETTLE_TIME_MS)) {
                continue;
            }

            if (l.exists && r.exists) {
                bool localChanged = !hasBase || !sameSig(l, baseIt->second.localSize, baseIt->second.localMtime);
                bool remoteChanged = !hasBase || !sameSig(r, baseIt->second.remoteSize, baseIt->second.remoteMtime);
                if (!localChanged && !remoteChanged) {
                    continue;
                }
                if (localChanged && !remoteChanged) {
                    uploads.push_back(key);
                }
                else if (!localChanged && remoteChanged) {
                    downloads.push_back(key);
                }
                else if (looksIdentical(l, r)) {
                    setBase(key, l, r);
                }
                else {
                    conflicts.push_back(key);
                }
            }
            else if (l.exists) {
                if (!hasBase || !sameSig(l, baseIt->second.localSize, baseIt->second.localMtime)) {
                    uploads.push_back(key);
                }
                else {
                    localDeletes.push_back(key);
                }
            }
            else if (r.exists) {
                if (!hasBase || !sameSig(r, baseIt->second.remoteSize, baseIt->second.remoteMtime)) {
                    downloads.push_back(key);
                }
                else {
                    remoteDeletes.push_back(key);
                }
            }
            else if (hasBase) {
                m_Base.erase(baseIt);
                m_StateDirty = true;
            }
        }

        // Guard against wiping one side when the other suddenly looks empty,
        // for example when a drive was unplugged or the folder was replaced.
        size_t deletes = localDeletes.size() + remoteDeletes.size();
        if (deletes >= MASS_DELETE_MIN_FILES && deletes * 2 > m_Base.size()) {
            if (!m_WarnedMassDelete) {
                ClipboardSync::showStreamStatus(QString("Folder sync: skipped deleting %1 files because more than half "
                                                        "of the folder disappeared. Check both folders.").arg(deletes), true);
                m_WarnedMassDelete = true;
            }
            localDeletes.clear();
            remoteDeletes.clear();
        }
        else {
            m_WarnedMassDelete = false;
        }

        int done = 0, uploaded = 0, downloaded = 0, deleted = 0, conflicted = 0;
        int total = (int)(uploads.size() + downloads.size() + localDeletes.size() + remoteDeletes.size() + conflicts.size());
        m_LastStatus.invalidate();
        bool hadError = false;

        try {
            for (const QString& key : conflicts) {
                checkStop();
                if (resolveConflict(local[key], remote[key])) {
                    conflicted++;
                }
                else {
                    hadError = true;
                }
                m_Base.erase(key);
                m_StateDirty = true;
                done++;
            }
            for (const QString& key : remoteDeletes) {
                checkStop();
                if (deleteRemote(remote[key].path)) {
                    m_Base.erase(key);
                    m_StateDirty = true;
                    deleted++;
                }
                else {
                    hadError = true;
                }
                done++;
            }
            for (const QString& key : localDeletes) {
                checkStop();
                if (deleteLocal(local[key].path)) {
                    m_Base.erase(key);
                    m_StateDirty = true;
                    deleted++;
                }
                else {
                    hadError = true;
                }
                done++;
            }
            for (const QString& key : uploads) {
                checkStop();
                m_FileIndex = done + 1;
                m_FileCount = total;
                if (upload(key, local[key])) {
                    uploaded++;
                }
                else {
                    hadError = true;
                }
                done++;
            }
            for (const QString& key : downloads) {
                checkStop();
                m_FileIndex = done + 1;
                m_FileCount = total;
                if (download(key, remote[key])) {
                    downloaded++;
                }
                else {
                    hadError = true;
                }
                done++;
            }
        }
        catch (const StopRequested&) {
            saveState();
            return false;
        }

        saveState();

        if (uploaded + downloaded + deleted + conflicted > 0) {
            QStringList parts;
            if (uploaded) parts << formatCount(uploaded, "sent");
            if (downloaded) parts << formatCount(downloaded, "received");
            if (deleted) parts << formatCount(deleted, "moved to trash");
            if (conflicted) parts << formatCount(conflicted, "conflicts kept as copies");
            ClipboardSync::showStreamStatus("Folder sync: " + parts.join(", ") + (hadError ? " (some files failed, will retry)" : ""), true);
        }
        else if (hadError) {
            reportError(m_LastError);
        }
        if (!hadError) {
            m_LastReportedError.clear();
        }
        return true;
    }

private:
    void checkStop()
    {
        if (m_StopRequested()) {
            throw StopRequested();
        }
    }

    static QString formatBytes(qint64 bytes)
    {
        if (bytes >= 1024LL * 1024 * 1024) {
            return QString::number(bytes / (1024.0 * 1024 * 1024), 'f', 2) + " GB";
        }
        if (bytes >= 1024 * 1024) {
            return QString::number(bytes / (1024.0 * 1024), 'f', 1) + " MB";
        }
        if (bytes >= 1024) {
            return QString::number(bytes / 1024.0, 'f', 0) + " KB";
        }
        return QString::number(bytes) + " B";
    }

    // Shows "Folder sync (2/5): uploading report.pdf 45% (12.3 MB / 27.0 MB)"
    void progress(const char* verb, const QString& path, qint64 transferred, qint64 size)
    {
        bool finished = transferred >= size;
        if (!finished && m_LastStatus.isValid() && m_LastStatus.elapsed() < 300) {
            return;
        }
        m_LastStatus.restart();
        int percent = size > 0 ? (int)(transferred * 100 / size) : 100;
        ClipboardSync::showStreamStatus(QString("Folder sync (%1/%2): %3 %4 %5% (%6 / %7)")
                                            .arg(m_FileIndex)
                                            .arg(m_FileCount)
                                            .arg(verb, path)
                                            .arg(percent)
                                            .arg(formatBytes(transferred), formatBytes(size)),
                                        false);
    }

    void reportError(const QString& message)
    {
        // Only show each distinct error once until syncing succeeds again
        if (message == m_LastReportedError) {
            return;
        }
        m_LastReportedError = message;
        ClipboardSync::showStreamStatus("Folder sync error: " + message, true);
    }

    void fail(const QString& message)
    {
        m_LastError = message;
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Folder sync: %s", qPrintable(message));
    }

    QString localPath(const QString& relative) const
    {
        return m_LocalRoot + "/" + relative;
    }

    void setBase(const QString& key, const FileSig& local, const FileSig& remote)
    {
        BaseEntry entry;
        entry.path = local.exists ? local.path : remote.path;
        entry.localSize = local.size;
        entry.localMtime = local.mtime;
        entry.remoteSize = remote.size;
        entry.remoteMtime = remote.mtime;
        m_Base[key] = entry;
        m_StateDirty = true;
    }

    FileSig statLocal(const QString& relative)
    {
        FileSig sig;
        QFileInfo info(localPath(relative));
        if (info.isFile()) {
            sig.exists = true;
            sig.path = relative;
            sig.size = info.size();
            sig.mtime = info.lastModified().toMSecsSinceEpoch();
        }
        return sig;
    }

    std::map<QString, FileSig> scanLocal()
    {
        std::map<QString, FileSig> files;
        QDir root(m_LocalRoot);
        QDirIterator it(m_LocalRoot, QDir::Files | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot,
                        QDirIterator::Subdirectories);
        while (it.hasNext()) {
            it.next();
            QFileInfo info = it.fileInfo();
            if (info.isSymLink()) {
                continue;
            }
            QString relative = root.relativeFilePath(info.absoluteFilePath());
            if (relative.startsWith("../") || isIgnoredPath(relative)) {
                continue;
            }
            FileSig sig;
            sig.exists = true;
            sig.path = relative;
            sig.size = info.size();
            sig.mtime = info.lastModified().toMSecsSinceEpoch();
            files[keyFor(relative)] = sig;
        }
        return files;
    }

    void parseList(const QString& xml, QString& rootId, qint64& now, std::map<QString, FileSig>& files)
    {
        QXmlStreamReader reader(xml);
        while (!reader.atEnd()) {
            if (reader.readNext() != QXmlStreamReader::StartElement) {
                continue;
            }
            if (reader.name() == QLatin1String("root_id")) {
                rootId = reader.readElementText();
            }
            else if (reader.name() == QLatin1String("now")) {
                now = reader.readElementText().toLongLong();
            }
            else if (reader.name() == QLatin1String("file")) {
                FileSig sig;
                sig.exists = true;
                while (reader.readNextStartElement()) {
                    QString value = reader.readElementText();
                    if (reader.name() == QLatin1String("path")) {
                        sig.path = QString::fromUtf8(QByteArray::fromHex(value.toLatin1()));
                    }
                    else if (reader.name() == QLatin1String("size")) {
                        sig.size = value.toLongLong();
                    }
                    else if (reader.name() == QLatin1String("mtime")) {
                        sig.mtime = value.toLongLong();
                    }
                }
                if (!sig.path.isEmpty() && !isIgnoredPath(sig.path)) {
                    files[keyFor(sig.path)] = sig;
                }
            }
        }
        if (reader.hasError()) {
            throw std::runtime_error("Invalid file list from the host");
        }
    }

    QString hostRequest(const QString& command, const QString& arguments)
    {
        QString xml = m_Http.openConnectionToString(m_Http.m_BaseUrlHttps, command, arguments, REQUEST_TIMEOUT_MS);
        NvHTTP::verifyResponseStatus(xml);
        return xml;
    }

    template<typename Fn>
    bool guarded(const QString& what, Fn fn)
    {
        try {
            fn();
            return true;
        }
        catch (const StopRequested&) {
            throw;
        }
        catch (const GfeHttpResponseException& e) {
            fail(what + ": " + e.toQString());
        }
        catch (const QtNetworkReplyException& e) {
            fail(what + ": " + e.toQString());
        }
        catch (const std::exception& e) {
            fail(what + ": " + QString::fromUtf8(e.what()));
        }
        return false;
    }

    bool upload(const QString& key, const FileSig& local)
    {
        return guarded("Can't send " + local.path, [&]() {
            QFile file(localPath(local.path));
            if (!file.open(QIODevice::ReadOnly)) {
                throw std::runtime_error(file.errorString().toStdString());
            }
            QString pathArg = "path=" + hexPath(local.path);
            qint64 offset = 0;
            progress("uploading", local.path, 0, local.size);
            do {
                checkStop();
                QByteArray chunk = file.read(UPLOAD_CHUNK_SIZE);
                QString xml = m_Http.postToString(m_Http.m_BaseUrlHttps, "sync/write",
                                                  pathArg + "&offset=" + QString::number(offset),
                                                  chunk, REQUEST_TIMEOUT_MS);
                NvHTTP::verifyResponseStatus(xml);
                offset += chunk.size();
                progress("uploading", local.path, offset, local.size);
                if (chunk.isEmpty()) {
                    break;
                }
            } while (!file.atEnd());
            file.close();

            // Skip the commit if the file changed while we were sending it
            FileSig now = statLocal(local.path);
            if (!now.exists || now.size != offset || now.mtime != local.mtime) {
                throw std::runtime_error("the file changed while it was being sent");
            }

            QString xml = hostRequest("sync/commit", pathArg + "&size=" + QString::number(offset) +
                                                         "&mtime=" + QString::number(local.mtime));
            FileSig remote;
            remote.exists = true;
            remote.path = local.path;
            remote.size = NvHTTP::getXmlString(xml, "size").toLongLong();
            remote.mtime = NvHTTP::getXmlString(xml, "mtime").toLongLong();
            setBase(key, local, remote);
        });
    }

    bool download(const QString& key, const FileSig& remote)
    {
        return guarded("Can't receive " + remote.path, [&]() {
            QString target = localPath(remote.path);
            if (QFileInfo(target).isDir()) {
                throw std::runtime_error("a folder already uses this name");
            }
            QDir().mkpath(QFileInfo(target).absolutePath());

            QString partial = target + PARTIAL_SUFFIX;
            QFile file(partial);
            if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                throw std::runtime_error(file.errorString().toStdString());
            }

            qint64 offset = 0;
            progress("downloading", remote.path, 0, remote.size);
            while (offset < remote.size) {
                checkStop();
                QByteArray chunk = m_Http.openConnectionToBytes(m_Http.m_BaseUrlHttps, "sync/read",
                                                                QString("path=%1&offset=%2&length=%3")
                                                                    .arg(hexPath(remote.path))
                                                                    .arg(offset)
                                                                    .arg(DOWNLOAD_CHUNK_SIZE),
                                                                REQUEST_TIMEOUT_MS);
                if (chunk.isEmpty()) {
                    break;
                }
                if (file.write(chunk) != chunk.size()) {
                    throw std::runtime_error(file.errorString().toStdString());
                }
                offset += chunk.size();
                progress("downloading", remote.path, offset, remote.size);
            }
            if (offset != remote.size) {
                file.remove();
                throw std::runtime_error("the file changed on the host while it was being received");
            }
            file.setFileTime(QDateTime::fromMSecsSinceEpoch(remote.mtime), QFileDevice::FileModificationTime);
            file.close();

            if (QFile::exists(target) && !QFile::remove(target)) {
                QFile::remove(partial);
                throw std::runtime_error("the local file is in use");
            }
            if (!QFile::rename(partial, target)) {
                QFile::remove(partial);
                throw std::runtime_error("can't replace the local file");
            }

            setBase(key, statLocal(remote.path), remote);
        });
    }

    bool deleteLocal(const QString& relative)
    {
        return guarded("Can't move " + relative + " to the trash", [&]() {
            QString target = m_LocalRoot + "/" TRASH_FOLDER "/" +
                             QDateTime::currentDateTime().toString("yyyyMMdd-HHmmss") + "/" + relative;
            QDir().mkpath(QFileInfo(target).absolutePath());
            if (QFile::exists(target)) {
                target += "." + QString::number(QDateTime::currentMSecsSinceEpoch());
            }
            if (!QFile::rename(localPath(relative), target)) {
                throw std::runtime_error("the file is in use");
            }
        });
    }

    bool deleteRemote(const QString& relative)
    {
        return guarded("Can't move " + relative + " to the host trash", [&]() {
            hostRequest("sync/delete", "path=" + hexPath(relative));
        });
    }

    bool resolveConflict(const FileSig& local, const FileSig& remote)
    {
        // Keep the newer copy under the original name and rename the older
        // one on its own side. The next cycle copies both to the other side.
        if (local.mtime >= remote.mtime) {
            QString renamed = conflictName(remote.path, "host");
            return guarded("Can't keep both copies of " + remote.path, [&]() {
                hostRequest("sync/rename", "from=" + hexPath(remote.path) + "&to=" + hexPath(renamed));
            });
        }
        else {
            QString renamed = conflictName(local.path, "local");
            return guarded("Can't keep both copies of " + local.path, [&]() {
                if (!QFile::rename(localPath(local.path), localPath(renamed))) {
                    throw std::runtime_error("the file is in use");
                }
            });
        }
    }

    void loadState()
    {
        QFile file(m_StatePath);
        if (!file.open(QIODevice::ReadOnly)) {
            return;
        }
        QJsonObject root = QJsonDocument::fromJson(file.readAll()).object();
        m_RootId = root.value("rootId").toString();
        QJsonObject files = root.value("files").toObject();
        for (auto it = files.begin(); it != files.end(); ++it) {
            QJsonObject value = it.value().toObject();
            BaseEntry entry;
            entry.path = value.value("path").toString();
            entry.localSize = (qint64)value.value("ls").toDouble();
            entry.localMtime = (qint64)value.value("lm").toDouble();
            entry.remoteSize = (qint64)value.value("rs").toDouble();
            entry.remoteMtime = (qint64)value.value("rm").toDouble();
            m_Base[it.key()] = entry;
        }
    }

    void saveState()
    {
        if (!m_StateDirty) {
            return;
        }
        QJsonObject files;
        for (const auto& [key, entry] : m_Base) {
            QJsonObject value;
            value["path"] = entry.path;
            value["ls"] = (double)entry.localSize;
            value["lm"] = (double)entry.localMtime;
            value["rs"] = (double)entry.remoteSize;
            value["rm"] = (double)entry.remoteMtime;
            files[key] = value;
        }
        QJsonObject root;
        root["rootId"] = m_RootId;
        root["localRoot"] = m_LocalRoot;
        root["files"] = files;

        QSaveFile file(m_StatePath);
        if (file.open(QIODevice::WriteOnly)) {
            file.write(QJsonDocument(root).toJson(QJsonDocument::Compact));
            if (file.commit()) {
                m_StateDirty = false;
            }
        }
    }

    NvHTTP m_Http;
    QString m_LocalRoot;
    std::function<bool()> m_StopRequested;
    QString m_StatePath;
    QString m_RootId;
    std::map<QString, BaseEntry> m_Base;
    bool m_StateDirty = false;
    bool m_WarnedMassDelete = false;
    QString m_LastError;
    QString m_LastReportedError;
    QElapsedTimer m_LastStatus;
    int m_FileIndex = 0;
    int m_FileCount = 0;
};

}

FolderSync::FolderSync(NvComputer* computer, QString localRoot)
    : m_Computer(computer),
      m_LocalRoot(QDir::fromNativeSeparators(localRoot)),
      m_Stop(false)
{
    setObjectName("Folder sync");
}

FolderSync::~FolderSync()
{
    {
        QMutexLocker locker(&m_Mutex);
        m_Stop = true;
        m_StopCondition.wakeAll();
    }
    wait();
}

bool FolderSync::sleepUnlessStopped(int ms)
{
    QMutexLocker locker(&m_Mutex);
    if (!m_Stop) {
        m_StopCondition.wait(&m_Mutex, ms);
    }
    return !m_Stop;
}

void FolderSync::run()
{
    auto stopRequested = [this]() {
        QMutexLocker locker(&m_Mutex);
        return m_Stop;
    };

    // Give the stream a moment to start before the first scan
    if (!sleepUnlessStopped(2000)) {
        return;
    }

    Syncer syncer(m_Computer, m_LocalRoot, stopRequested);
    ClipboardSync::showStreamStatus("Folder sync on: " + QDir::toNativeSeparators(m_LocalRoot), true);
    while (!stopRequested()) {
        if (!syncer.runCycle()) {
            break;
        }
        if (!sleepUnlessStopped(SYNC_INTERVAL_MS)) {
            break;
        }
    }
}
