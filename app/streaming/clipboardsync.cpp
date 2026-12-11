#include "clipboardsync.h"
#include "session.h"
#include "backend/nvcomputer.h"
#include "backend/nvhttp.h"

#include <Limelight.h>
#include "SDL_compat.h"

#include <QBuffer>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QRunnable>
#include <QStandardPaths>
#include <QThreadPool>
#include <QXmlStreamReader>

#include <atomic>
#include <functional>
#include <stdexcept>
#include <string.h>
#include <vector>

#ifdef Q_OS_WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#endif

// Downloads use larger chunks. Uploads stay small because NvHTTP aborts
// requests whose body hasn't been sent within its 5 second connect timeout.
#define CHUNK_SIZE (4 * 1024 * 1024)
#define UPLOAD_CHUNK_SIZE (1024 * 1024)
#define TRANSFER_TIMEOUT_MS 120000
#define STATUS_HIDE_DELAY_MS 5000

namespace {

// Contents read from the local clipboard
struct LocalContent
{
    bool hasText = false;
    QString text;
    QByteArray image; // BMP or PNG file bytes
    QStringList files;
};

// Contents to place on the local clipboard
struct ApplyPayload
{
    bool hasText = false;
    QString text;
    QByteArray dib;
    QByteArray png;
    QStringList files;
    QString doneMessage;
};

// One file or folder to upload
struct UploadItem
{
    bool isDir;
    QString relativePath;
    QString sourcePath;
    qint64 size;
};

// One entry advertised by the host
struct RemoteEntry
{
    int index = -1;
    QString kind;
    QString path;
    qint64 size = 0;
    QString type;
};

std::atomic<bool> s_Busy { false };
std::atomic<int> s_StatusGeneration { 0 };

class FunctionTask : public QRunnable
{
public:
    explicit FunctionTask(std::function<void()> fn) : m_Fn(std::move(fn)) {}
    void run() override { m_Fn(); }

private:
    std::function<void()> m_Fn;
};

Uint32 hideStatusCallback(Uint32, void* param)
{
    int generation = (int)(intptr_t)param;
    if (generation == s_StatusGeneration) {
        if (Session* session = Session::get()) {
            session->getOverlayManager().setOverlayState(Overlay::OverlayStatusUpdate, false);
        }
    }
    return 0;
}

void showStatusImpl(const QString& text, bool autoHide)
{
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "Clipboard sync: %s", qPrintable(text));

    Session* session = Session::get();
    if (session == nullptr) {
        return;
    }

    QByteArray utf8 = text.toUtf8();
    session->getOverlayManager().updateOverlayText(Overlay::OverlayStatusUpdate, utf8.constData());
    session->getOverlayManager().setOverlayState(Overlay::OverlayStatusUpdate, true);

    int generation = ++s_StatusGeneration;
    if (autoHide) {
        SDL_AddTimer(STATUS_HIDE_DELAY_MS, hideStatusCallback, (void*)(intptr_t)generation);
    }
}

QString formatBytes(qint64 bytes)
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

class Progress
{
public:
    Progress(QString verb, qint64 total) : m_Verb(std::move(verb)), m_Total(total), m_Done(0)
    {
        m_Timer.start();
        report(true);
    }

    void add(qint64 bytes)
    {
        m_Done += bytes;
        report(m_Done >= m_Total);
    }

private:
    void report(bool force)
    {
        if (!force && m_Timer.elapsed() < 300) {
            return;
        }
        m_Timer.restart();

        int percent = m_Total > 0 ? (int)(m_Done * 100 / m_Total) : 100;
        showStatusImpl(QString("Clipboard: %1... %2% (%3 / %4)")
                       .arg(m_Verb)
                       .arg(percent)
                       .arg(formatBytes(m_Done), formatBytes(m_Total)),
                   false);
    }

    QString m_Verb;
    qint64 m_Total;
    qint64 m_Done;
    QElapsedTimer m_Timer;
};

bool isSafeRelativePath(const QString& path)
{
    if (path.isEmpty() || path.size() > 4096) {
        return false;
    }

    static const QStringList reserved = { "CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$" };
    for (const QString& component : path.split('/')) {
        if (component.isEmpty() || component == "." || component == ".." || component.size() > 255) {
            return false;
        }
        for (QChar c : component) {
            if (c.unicode() < 0x20 || QString("\\:*?\"<>|").contains(c)) {
                return false;
            }
        }
        if (component.endsWith('.') || component.endsWith(' ')) {
            return false;
        }
        QString stem = component.section('.', 0, 0).toUpper();
        if (reserved.contains(stem) ||
                (stem.size() == 4 && (stem.startsWith("COM") || stem.startsWith("LPT")) && stem[3].isDigit())) {
            return false;
        }
    }
    return true;
}

QString fileCountText(int files, int dirs)
{
    QStringList parts;
    if (files > 0) {
        parts.append(QString("%1 file%2").arg(files).arg(files == 1 ? "" : "s"));
    }
    if (dirs > 0) {
        parts.append(QString("%1 folder%2").arg(dirs).arg(dirs == 1 ? "" : "s"));
    }
    return parts.join(", ");
}

QString describeError(const std::exception& e)
{
    if (auto gfe = dynamic_cast<const GfeHttpResponseException*>(&e)) {
        return gfe->toQString();
    }
    if (auto net = dynamic_cast<const QtNetworkReplyException*>(&e)) {
        return net->toQString();
    }
    return QString::fromUtf8(e.what());
}

bool isUnsupportedHostError(const std::exception& e)
{
    if (auto gfe = dynamic_cast<const GfeHttpResponseException*>(&e)) {
        return gfe->getStatusCode() == 404;
    }
    if (auto net = dynamic_cast<const QtNetworkReplyException*>(&e)) {
        return net->getError() == QNetworkReply::ContentNotFoundError;
    }
    return false;
}

void typeTextOnHost(QString text)
{
    // Sending both CR and LF leads to two newlines on the host
    text.replace("\r\n", "\n");
    QByteArray utf8 = text.toUtf8();
    LiSendUtf8TextEvent(utf8.constData(), (unsigned int)utf8.size());
}

#ifdef Q_OS_WIN32

bool openClipboard(HWND owner)
{
    for (int attempt = 0; attempt < 20; attempt++) {
        if (OpenClipboard(owner)) {
            return true;
        }
        Sleep(25);
    }
    return false;
}

QByteArray copyGlobal(HANDLE handle)
{
    QByteArray data;
    if (handle == nullptr) {
        return data;
    }
    SIZE_T size = GlobalSize(handle);
    const char* ptr = (const char*)GlobalLock(handle);
    if (ptr != nullptr) {
        data = QByteArray(ptr, (int)size);
        GlobalUnlock(handle);
    }
    return data;
}

bool setGlobal(UINT format, const void* data, size_t size)
{
    HGLOBAL handle = GlobalAlloc(GMEM_MOVEABLE, size);
    if (handle == nullptr) {
        return false;
    }
    void* dest = GlobalLock(handle);
    if (dest == nullptr) {
        GlobalFree(handle);
        return false;
    }
    memcpy(dest, data, size);
    GlobalUnlock(handle);
    if (SetClipboardData(format, handle) == nullptr) {
        GlobalFree(handle);
        return false;
    }
    return true;
}

quint32 readLe32(const QByteArray& data, int offset)
{
    return (quint32)(quint8)data[offset] |
           ((quint32)(quint8)data[offset + 1] << 8) |
           ((quint32)(quint8)data[offset + 2] << 16) |
           ((quint32)(quint8)data[offset + 3] << 24);
}

void appendLe32(QByteArray& out, quint32 value)
{
    for (int i = 0; i < 4; i++) {
        out.append((char)((value >> (8 * i)) & 0xFF));
    }
}

// Wraps a packed DIB from the clipboard into a BMP file
QByteArray bmpFromDib(const QByteArray& dib)
{
    if (dib.size() < 40) {
        return QByteArray();
    }

    quint32 headerSize = readLe32(dib, 0);
    if (headerSize < 40 || headerSize > (quint32)dib.size()) {
        return QByteArray();
    }
    quint32 bitCount = (quint8)dib[14] | ((quint8)dib[15] << 8);
    quint32 compression = readLe32(dib, 16);
    quint32 colorsUsed = readLe32(dib, 32);

    quint32 masks = 0;
    if (headerSize == 40) {
        if (compression == 3) {
            masks = 12;
        }
        else if (compression == 6) {
            masks = 16;
        }
    }
    quint32 palette = colorsUsed;
    if (palette == 0 && bitCount <= 8) {
        palette = 1u << bitCount;
    }
    if (palette > 256) {
        return QByteArray();
    }
    quint32 pixelOffset = headerSize + masks + palette * 4;
    if (pixelOffset > (quint32)dib.size()) {
        return QByteArray();
    }

    QByteArray bmp("BM");
    appendLe32(bmp, (quint32)dib.size() + 14);
    appendLe32(bmp, 0);
    appendLe32(bmp, pixelOffset + 14);
    bmp.append(dib);
    return bmp;
}

LocalContent readLocalClipboard()
{
    LocalContent content;
    if (!openClipboard(nullptr)) {
        return content;
    }

    if (IsClipboardFormatAvailable(CF_HDROP)) {
        HDROP drop = (HDROP)GetClipboardData(CF_HDROP);
        if (drop != nullptr) {
            UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
            for (UINT i = 0; i < count; i++) {
                UINT length = DragQueryFileW(drop, i, nullptr, 0);
                std::vector<wchar_t> name(length + 1);
                DragQueryFileW(drop, i, name.data(), length + 1);
                content.files.append(QDir::fromNativeSeparators(QString::fromWCharArray(name.data(), (int)length)));
            }
        }
    }

    if (content.files.isEmpty()) {
        if (IsClipboardFormatAvailable(CF_UNICODETEXT)) {
            HANDLE handle = GetClipboardData(CF_UNICODETEXT);
            const wchar_t* text = handle ? (const wchar_t*)GlobalLock(handle) : nullptr;
            if (text != nullptr) {
                size_t maxChars = GlobalSize(handle) / sizeof(wchar_t);
                content.text = QString::fromWCharArray(text, (int)wcsnlen(text, maxChars));
                content.hasText = true;
                GlobalUnlock(handle);
            }
        }

        if (IsClipboardFormatAvailable(CF_DIB)) {
            content.image = bmpFromDib(copyGlobal(GetClipboardData(CF_DIB)));
        }
        UINT pngFormat = RegisterClipboardFormatW(L"PNG");
        if (content.image.isEmpty() && pngFormat != 0 && IsClipboardFormatAvailable(pngFormat)) {
            content.image = copyGlobal(GetClipboardData(pngFormat));
        }
    }

    CloseClipboard();
    return content;
}

HWND clipboardOwnerWindow()
{
    // A hidden message-only window that lives for the whole process,
    // created on the main thread the first time it's needed.
    static HWND window = CreateWindowExW(0, L"STATIC", L"Moonlight clipboard", 0, 0, 0, 0, 0,
                                         HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
    return window;
}

bool writeLocalClipboard(const ApplyPayload& payload)
{
    if (!openClipboard(clipboardOwnerWindow())) {
        return false;
    }

    EmptyClipboard();
    bool ok = true;

    if (payload.hasText) {
        std::wstring text = payload.text.toStdWString();
        ok &= setGlobal(CF_UNICODETEXT, text.c_str(), (text.size() + 1) * sizeof(wchar_t));
    }
    if (!payload.dib.isEmpty()) {
        ok &= setGlobal(CF_DIB, payload.dib.constData(), payload.dib.size());
    }
    if (!payload.png.isEmpty()) {
        UINT pngFormat = RegisterClipboardFormatW(L"PNG");
        if (pngFormat != 0) {
            setGlobal(pngFormat, payload.png.constData(), payload.png.size());
        }
    }
    if (!payload.files.isEmpty()) {
        std::wstring list;
        for (const QString& file : payload.files) {
            list += QDir::toNativeSeparators(file).toStdWString();
            list.push_back(L'\0');
        }
        list.push_back(L'\0');

        DROPFILES header = {};
        header.pFiles = sizeof(DROPFILES);
        header.fWide = TRUE;
        QByteArray data((const char*)&header, sizeof(header));
        data.append((const char*)list.data(), (int)(list.size() * sizeof(wchar_t)));
        ok &= setGlobal(CF_HDROP, data.constData(), data.size());

        UINT effectFormat = RegisterClipboardFormatW(L"Preferred DropEffect");
        DWORD effect = DROPEFFECT_COPY;
        if (effectFormat != 0) {
            setGlobal(effectFormat, &effect, sizeof(effect));
        }
    }

    CloseClipboard();
    return ok;
}

#else

LocalContent readLocalClipboard()
{
    LocalContent content;
    if (SDL_HasClipboardText()) {
        char* text = SDL_GetClipboardText();
        if (text != nullptr) {
            content.text = QString::fromUtf8(text);
            content.hasText = true;
            SDL_free(text);
        }
    }
    return content;
}

bool writeLocalClipboard(const ApplyPayload& payload)
{
    if (payload.hasText) {
        return SDL_SetClipboardText(payload.text.toUtf8().constData()) == 0;
    }
    return false;
}

#endif

// Convert any image file Qt can read to a 24-bit BMP file
QByteArray toBmp(const QByteArray& image)
{
    if (image.startsWith("BM")) {
        return image;
    }
    QImage decoded = QImage::fromData(image);
    if (decoded.isNull()) {
        return QByteArray();
    }
    QByteArray bmp;
    QBuffer buffer(&bmp);
    buffer.open(QIODevice::WriteOnly);
    decoded.convertToFormat(QImage::Format_RGB888).save(&buffer, "BMP");
    return bmp;
}

void postChunk(NvHTTP& http, const QString& arguments, const QByteArray& body)
{
    QString xml = http.postToString(http.m_BaseUrlHttps, "clipboard/upload/chunk", arguments, body, TRANSFER_TIMEOUT_MS);
    NvHTTP::verifyResponseStatus(xml);
}

void uploadToHost(NvComputer* computer, LocalContent content)
{
    NvHTTP http(computer);

    // Gather everything we need to send
    std::vector<UploadItem> items;
    int fileCount = 0, dirCount = 0;
    qint64 total = 0;
    for (const QString& path : content.files) {
        QFileInfo info(path);
        QString top = info.fileName();
        if (top.isEmpty()) {
            continue;
        }
        if (info.isDir()) {
            items.push_back({ true, top, path, 0 });
            dirCount++;
            QDir base(path);
            QDirIterator it(path, QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System,
                            QDirIterator::Subdirectories);
            while (it.hasNext()) {
                it.next();
                QFileInfo entry = it.fileInfo();
                if (entry.isSymLink()) {
                    continue;
                }
                QString relative = top + "/" + base.relativeFilePath(entry.absoluteFilePath());
                if (entry.isDir()) {
                    items.push_back({ true, relative, entry.absoluteFilePath(), 0 });
                }
                else if (entry.isFile()) {
                    items.push_back({ false, relative, entry.absoluteFilePath(), entry.size() });
                    total += entry.size();
                    fileCount++;
                }
            }
        }
        else if (info.isFile()) {
            items.push_back({ false, top, path, info.size() });
            total += info.size();
            fileCount++;
        }
    }

    QByteArray image;
    if (items.empty() && !content.image.isEmpty()) {
        image = toBmp(content.image);
    }
    QByteArray text = content.hasText ? content.text.toUtf8() : QByteArray();
    total += image.size() + text.size();

    if (items.empty() && image.isEmpty() && !content.hasText) {
        showStatusImpl("Clipboard: nothing to send (local clipboard is empty)", true);
        return;
    }

    QString id;
    try {
        QString xml = http.openConnectionToString(http.m_BaseUrlHttps, "clipboard/upload/begin", nullptr, TRANSFER_TIMEOUT_MS);
        NvHTTP::verifyResponseStatus(xml);
        id = NvHTTP::getXmlString(xml, "id");
    }
    catch (const std::exception& e) {
        if (isUnsupportedHostError(e) && content.hasText) {
            typeTextOnHost(content.text);
            showStatusImpl("Host doesn't support clipboard sync. Typed the text instead.", true);
        }
        else if (isUnsupportedHostError(e)) {
            showStatusImpl("Host doesn't support clipboard sync (install the patched Sunshine)", true);
        }
        else {
            showStatusImpl("Clipboard sync failed: " + describeError(e), true);
        }
        return;
    }

    try {
        Progress progress("sending to host", total);
        QString base = "id=" + id;

        if (content.hasText) {
            for (qint64 offset = 0; offset == 0 || offset < text.size(); offset += UPLOAD_CHUNK_SIZE) {
                QByteArray chunk = text.mid(offset, UPLOAD_CHUNK_SIZE);
                postChunk(http, base + "&kind=text&offset=" + QString::number(offset), chunk);
                progress.add(chunk.size());
            }
        }

        for (qint64 offset = 0; offset < image.size(); offset += UPLOAD_CHUNK_SIZE) {
            QByteArray chunk = image.mid(offset, UPLOAD_CHUNK_SIZE);
            postChunk(http, base + "&kind=image&offset=" + QString::number(offset), chunk);
            progress.add(chunk.size());
        }

        for (const UploadItem& item : items) {
            QString pathArg = "&path=" + QString::fromLatin1(item.relativePath.toUtf8().toHex());
            if (item.isDir) {
                postChunk(http, base + "&kind=dir" + pathArg, QByteArray());
                continue;
            }

            QFile file(item.sourcePath);
            if (!file.open(QIODevice::ReadOnly)) {
                throw std::runtime_error(("Can't read " + item.sourcePath).toStdString());
            }
            qint64 offset = 0;
            do {
                QByteArray chunk = file.read(UPLOAD_CHUNK_SIZE);
                postChunk(http, base + "&kind=file&offset=" + QString::number(offset) + pathArg, chunk);
                offset += chunk.size();
                progress.add(chunk.size());
                if (chunk.isEmpty()) {
                    break;
                }
            } while (!file.atEnd());
        }

        QString xml = http.openConnectionToString(http.m_BaseUrlHttps, "clipboard/upload/finish", "id=" + id, TRANSFER_TIMEOUT_MS);
        NvHTTP::verifyResponseStatus(xml);
    }
    catch (const std::exception& e) {
        showStatusImpl("Clipboard sync failed: " + describeError(e), true);
        return;
    }

    QString what;
    if (!items.empty()) {
        what = fileCountText(fileCount, dirCount);
    }
    else if (!image.isEmpty() && content.hasText) {
        what = "text + image";
    }
    else if (!image.isEmpty()) {
        what = "image";
    }
    else {
        what = "text";
    }
    showStatusImpl("Sent " + what + " to the host clipboard. Press Ctrl+V on the host.", true);
}

std::vector<RemoteEntry> parseEntries(const QString& xml, QString& id, QString& textHex)
{
    std::vector<RemoteEntry> entries;
    QXmlStreamReader reader(xml);
    while (!reader.atEnd()) {
        if (reader.readNext() != QXmlStreamReader::StartElement) {
            continue;
        }
        if (reader.name() == QLatin1String("id")) {
            id = reader.readElementText();
        }
        else if (reader.name() == QLatin1String("text")) {
            textHex = reader.readElementText();
        }
        else if (reader.name() == QLatin1String("entry")) {
            RemoteEntry entry;
            while (reader.readNextStartElement()) {
                QString value = reader.readElementText();
                if (reader.name() == QLatin1String("index")) {
                    entry.index = value.toInt();
                }
                else if (reader.name() == QLatin1String("kind")) {
                    entry.kind = value;
                }
                else if (reader.name() == QLatin1String("path")) {
                    entry.path = QString::fromUtf8(QByteArray::fromHex(value.toLatin1()));
                }
                else if (reader.name() == QLatin1String("size")) {
                    entry.size = value.toLongLong();
                }
                else if (reader.name() == QLatin1String("type")) {
                    entry.type = value;
                }
            }
            entries.push_back(entry);
        }
    }
    return entries;
}

QByteArray fetchEntry(NvHTTP& http, const QString& id, const RemoteEntry& entry, Progress& progress, QIODevice* sink)
{
    QByteArray memory;
    qint64 offset = 0;
    while (offset < entry.size) {
        QByteArray chunk = http.openConnectionToBytes(http.m_BaseUrlHttps,
                                                      "clipboard/fetch",
                                                      QString("id=%1&index=%2&offset=%3&length=%4")
                                                          .arg(id)
                                                          .arg(entry.index)
                                                          .arg(offset)
                                                          .arg(CHUNK_SIZE),
                                                      TRANSFER_TIMEOUT_MS);
        if (chunk.isEmpty()) {
            break;
        }
        if (sink != nullptr) {
            if (sink->write(chunk) != chunk.size()) {
                throw std::runtime_error("Unable to write the downloaded file");
            }
        }
        else {
            memory.append(chunk);
        }
        offset += chunk.size();
        progress.add(chunk.size());
    }
    return memory;
}

void downloadFromHost(NvComputer* computer)
{
    NvHTTP http(computer);

    QString xml;
    try {
        xml = http.openConnectionToString(http.m_BaseUrlHttps, "clipboard/get", nullptr, TRANSFER_TIMEOUT_MS);
        NvHTTP::verifyResponseStatus(xml);
    }
    catch (const std::exception& e) {
        if (isUnsupportedHostError(e)) {
            showStatusImpl("Host doesn't support clipboard sync (install the patched Sunshine)", true);
        }
        else {
            showStatusImpl("Clipboard sync failed: " + describeError(e), true);
        }
        return;
    }

    QString id, textHex;
    std::vector<RemoteEntry> entries = parseEntries(xml, id, textHex);

    auto* payload = new ApplyPayload();
    if (!textHex.isNull()) {
        payload->text = QString::fromUtf8(QByteArray::fromHex(textHex.toLatin1()));
        payload->hasText = true;
    }

    qint64 total = 0;
    for (const RemoteEntry& entry : entries) {
        total += entry.size;
    }

    int fileCount = 0, dirCount = 0;
    bool gotImage = false;
    QString targetRoot;
    try {
        Progress progress("copying from host", total);

        for (const RemoteEntry& entry : entries) {
            if (entry.kind == QLatin1String("image")) {
                QByteArray image = fetchEntry(http, id, entry, progress, nullptr);
                if (entry.type == QLatin1String("image/png")) {
                    payload->png = image;
                    QImage decoded = QImage::fromData(image, "PNG");
                    QByteArray bmp;
                    QBuffer buffer(&bmp);
                    buffer.open(QIODevice::WriteOnly);
                    if (!decoded.isNull() && decoded.convertToFormat(QImage::Format_RGB888).save(&buffer, "BMP")) {
                        payload->dib = bmp.mid(14);
                    }
                }
                else if (image.startsWith("BM") && image.size() > 14) {
                    payload->dib = image.mid(14);
                }
                gotImage = !payload->dib.isEmpty() || !payload->png.isEmpty();
                continue;
            }

            if (!isSafeRelativePath(entry.path)) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Skipping unsafe path from host: %s", qPrintable(entry.path));
                continue;
            }

            if (targetRoot.isEmpty()) {
                QString downloads = QStandardPaths::writableLocation(QStandardPaths::DownloadLocation);
                if (downloads.isEmpty()) {
                    downloads = QDir::homePath();
                }
                targetRoot = downloads + "/Moonlight Clipboard/" + QDateTime::currentDateTime().toString("yyyyMMdd-HHmmss");
                if (!QDir().mkpath(targetRoot)) {
                    throw std::runtime_error(("Can't create " + targetRoot).toStdString());
                }
            }

            QString target = targetRoot + "/" + entry.path;
            QString top = targetRoot + "/" + entry.path.section('/', 0, 0);
            if (!payload->files.contains(top)) {
                payload->files.append(top);
            }

            if (entry.kind == QLatin1String("dir")) {
                QDir().mkpath(target);
                dirCount += entry.path.contains('/') ? 0 : 1;
                continue;
            }

            QDir().mkpath(QFileInfo(target).absolutePath());
            QFile file(target);
            if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                throw std::runtime_error(("Can't write " + target).toStdString());
            }
            fetchEntry(http, id, entry, progress, &file);
            fileCount++;
        }
    }
    catch (const std::exception& e) {
        delete payload;
        showStatusImpl("Clipboard sync failed: " + describeError(e), true);
        return;
    }

    if (!payload->hasText && !gotImage && payload->files.isEmpty()) {
        delete payload;
        showStatusImpl("Clipboard: the host clipboard is empty", true);
        return;
    }

    if (!payload->files.isEmpty()) {
        payload->doneMessage = "Copied " + fileCountText(fileCount, dirCount) + " from the host to " +
                               QDir::toNativeSeparators(targetRoot) + ". Press Ctrl+V here.";
    }
    else if (gotImage && payload->hasText) {
        payload->doneMessage = "Copied text + image from the host. Press Ctrl+V here.";
    }
    else if (gotImage) {
        payload->doneMessage = "Copied an image from the host. Press Ctrl+V here.";
    }
    else {
        payload->doneMessage = "Copied text from the host. Press Ctrl+V here.";
    }

#ifndef Q_OS_WIN32
    if (!payload->hasText) {
        payload->doneMessage = "Only text can be placed on the clipboard on this platform";
        if (!payload->files.isEmpty()) {
            payload->doneMessage = "Saved files to " + targetRoot;
        }
    }
#endif

    SDL_Event event = {};
    event.type = SDL_USEREVENT;
    event.user.code = SDL_CODE_CLIPBOARD_APPLY;
    event.user.data1 = payload;
    if (SDL_PushEvent(&event) != 1) {
        delete payload;
    }
}

bool beginTransfer()
{
    bool expected = false;
    if (!s_Busy.compare_exchange_strong(expected, true)) {
        showStatusImpl("Clipboard: a transfer is already running", true);
        return false;
    }
    return true;
}

}

void ClipboardSync::sendToHost(NvComputer* computer)
{
    if (computer == nullptr || !beginTransfer()) {
        return;
    }

    // The clipboard must be read on the main thread
    LocalContent content = readLocalClipboard();
    QThreadPool::globalInstance()->start(new FunctionTask([computer, content]() {
        uploadToHost(computer, content);
        s_Busy = false;
    }));
}

void ClipboardSync::fetchFromHost(NvComputer* computer)
{
    if (computer == nullptr || !beginTransfer()) {
        return;
    }

    showStatusImpl("Clipboard: reading the host clipboard...", false);
    QThreadPool::globalInstance()->start(new FunctionTask([computer]() {
        downloadFromHost(computer);
        s_Busy = false;
    }));
}

void ClipboardSync::applyOnMainThread(void* data)
{
    auto* payload = (ApplyPayload*)data;
    if (writeLocalClipboard(*payload)) {
        showStatusImpl(payload->doneMessage, true);
    }
    else if (!payload->files.isEmpty()) {
        showStatusImpl("Saved the files but couldn't update the local clipboard", true);
    }
    else {
        showStatusImpl("Clipboard sync: couldn't update the local clipboard", true);
    }
    delete payload;
}

void ClipboardSync::showStreamStatus(const QString& text, bool autoHide)
{
    showStatusImpl(text, autoHide);
}
