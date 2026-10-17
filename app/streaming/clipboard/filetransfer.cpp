#include "filetransfer.h"

#include <QDir>
#include <QFile>
#include <QRandomGenerator>
#include <QSet>
#include <QtDebug>

#include <algorithm>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

namespace Clipboard
{

static bool isReservedWindowsName(const QString& segment)
{
    static const QSet<QString> reserved {
        "con", "prn", "aux", "nul",
        "com1", "com2", "com3", "com4", "com5", "com6", "com7", "com8", "com9",
        "lpt1", "lpt2", "lpt3", "lpt4", "lpt5", "lpt6", "lpt7", "lpt8", "lpt9",
    };

    // The reserved names are reserved with any extension too
    QString stem = segment.section('.', 0, 0).toLower();
    return reserved.contains(stem);
}

bool isValidReceivedPath(const QString& path)
{
    QByteArray utf8 = path.toUtf8();
    if (path.isEmpty() || utf8.size() > k_MaxPathLength || path.startsWith('/')) {
        return false;
    }

    QStringList segments = path.split('/');
    if (segments.size() > k_MaxPathDepth) {
        return false;
    }

    for (const QString& segment : std::as_const(segments)) {
        if (segment.isEmpty() || segment == "." || segment == ".." ||
                segment.toUtf8().size() > k_MaxPathSegment ||
                segment.endsWith('.') || segment.endsWith(' ') ||
                isReservedWindowsName(segment)) {
            return false;
        }
        for (QChar c : segment) {
            if (c.unicode() < 0x20 || c.unicode() == 0x7F || c == '\\' || c == ':') {
                return false;
            }
        }
    }
    return true;
}

QString nameWithCounter(const QString& name, int n, bool dir)
{
    // "name (n).ext" for files, "name (n)" for directories, never past the segment limit: the
    // stem gives way first, then (for an extension that leaves no room) the name as a whole,
    // never splitting a surrogate pair
    QString stem = name, extension;
    int dot = name.lastIndexOf('.');
    if (!dir && dot > 0) {
        stem = name.left(dot);
        extension = name.mid(dot);
    }

    QString counter = QString(" (%1)").arg(n);
    if ((counter + extension).toUtf8().size() >= k_MaxPathSegment) {
        stem = name;
        extension.clear();
    }

    QString suffix = counter + extension;
    while (!stem.isEmpty() && (stem + suffix).toUtf8().size() > k_MaxPathSegment) {
        stem.chop(stem.size() >= 2 && stem.at(stem.size() - 1).isLowSurrogate() ? 2 : 1);
    }
    return stem + suffix;
}

QString ReceivedPathMapper::key(const QString& path)
{
    return path.normalized(QString::NormalizationForm_C).toCaseFolded();
}

QString ReceivedPathMapper::map(const QString& path, bool dir)
{
    int slash = path.lastIndexOf('/');
    QString parent = slash < 0 ? QString() : path.left(slash);
    QString name = slash < 0 ? path : path.mid(slash + 1);

    QString mappedParent;
    if (!parent.isEmpty()) {
        auto it = m_Directories.constFind(parent);
        if (it == m_Directories.cend()) {
            return QString();
        }
        mappedParent = *it + '/';
    }

    QString candidate = mappedParent + name;
    for (int n = 2; m_Taken.contains(key(candidate)); n++) {
        candidate = mappedParent + nameWithCounter(name, n, dir);
    }

    m_Taken.insert(key(candidate), 1);
    if (dir) {
        m_Directories.insert(path, candidate);
    }
    return candidate;
}

namespace {

struct WalkState
{
    qint64 maxTransferSize;
    LocalManifest* manifest;
    QString error;
    int skipped = 0;
};

QString errorFor(int error)
{
    return error == EACCES || error == EPERM ? Error::NotPermitted : Error::IoError;
}

// Records one entry whose metadata is st, then walks into it when it is a directory. dirFd is
// the entry's own opened directory (or -1 for a file); it is closed here.
bool addEntry(WalkState& state, const LocalEntry& base, const QString& relativePath, const struct stat& st, int dirFd, int depth)
{
    if (state.manifest->entries.size() >= k_MaxManifestEntries || depth > k_MaxPathDepth ||
            relativePath.toUtf8().size() > k_MaxPathLength) {
        state.error = Error::TooLarge;
        if (dirFd >= 0) {
            close(dirFd);
        }
        return false;
    }

    ManifestEntry entry;
    entry.index = state.manifest->entries.size();

    // macOS hands out decomposed (NFD) names; hosts expect the composed form
    entry.path = relativePath.normalized(QString::NormalizationForm_C);
    entry.dir = S_ISDIR(st.st_mode);
    entry.size = entry.dir ? 0 : st.st_size;
    entry.mtime = st.st_mtimespec.tv_sec;

    LocalEntry local = base;
    local.dir = entry.dir;
    local.size = entry.size;
    local.device = st.st_dev;
    local.inode = st.st_ino;

    if (!entry.dir) {
        state.manifest->fileCount++;
        state.manifest->totalBytes += entry.size;
        if (state.manifest->totalBytes > state.maxTransferSize) {
            state.error = Error::TooLarge;
            return false;
        }
    }

    state.manifest->entries.append(entry);
    state.manifest->local.append(local);

    if (!entry.dir) {
        return true;
    }

    DIR* dir = fdopendir(dirFd);
    if (dir == nullptr) {
        state.error = errorFor(errno);
        close(dirFd);
        return false;
    }

    QList<QByteArray> names;
    while (struct dirent* dirEntry = readdir(dir)) {
        if (strcmp(dirEntry->d_name, ".") != 0 && strcmp(dirEntry->d_name, "..") != 0) {
            names.append(dirEntry->d_name);
        }
    }

    // A stable order makes manifests reproducible
    std::sort(names.begin(), names.end());

    bool ok = true;
    for (const QByteArray& native : std::as_const(names)) {
        QString name = QFile::decodeName(native);

        // Links are never followed and special files have no content to send. Names a
        // receiver must refuse (a ':', a trailing dot, a segment over 255 bytes, ...) are left
        // out too, as the host does for its own files, so one such name does not fail the copy.
        struct stat childSt;
        if (fstatat(dirfd(dir), native.constData(), &childSt, AT_SYMLINK_NOFOLLOW) != 0) {
            state.error = errorFor(errno);
            ok = false;
            break;
        }
        if ((!S_ISREG(childSt.st_mode) && !S_ISDIR(childSt.st_mode)) ||
                !isValidReceivedPath(name.normalized(QString::NormalizationForm_C))) {
            state.skipped++;
            continue;
        }

        int childFd = -1;
        if (S_ISDIR(childSt.st_mode)) {
            childFd = openat(dirfd(dir), native.constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            struct stat opened;
            if (childFd < 0) {
                state.error = errorFor(errno);
                ok = false;
                break;
            }
            if (fstat(childFd, &opened) != 0 || opened.st_dev != childSt.st_dev || opened.st_ino != childSt.st_ino) {
                // Replaced between listing and opening
                close(childFd);
                state.skipped++;
                continue;
            }
        }

        LocalEntry child = base;
        child.components.append(native);
        if (!addEntry(state, child, relativePath + '/' + name, childSt, childFd, depth + 1)) {
            ok = false;
            break;
        }
    }

    closedir(dir);
    return ok;
}

}

bool buildManifest(const QStringList& roots, qint64 maxTransferSize, LocalManifest* manifest, QString* errorCode)
{
    WalkState state { std::min(maxTransferSize, k_MaxTransferHardCap), manifest, QString() };
    QSet<QString> topLevel;

    for (QString root : roots) {
        while (root.size() > 1 && root.endsWith('/')) {
            root.chop(1);
        }

        // The copied item itself: never a link, never opened in a way that could block
        int fd = ::open(QFile::encodeName(root).constData(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        struct stat st;
        if (fd < 0) {
            if (errno == ELOOP) {
                state.skipped++;
                continue;
            }
            *errorCode = errorFor(errno);
            return false;
        }
        if (fstat(fd, &st) != 0) {
            *errorCode = errorFor(errno);
            close(fd);
            return false;
        }

        QString name = root.mid(root.lastIndexOf('/') + 1);
        if ((!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)) ||
                !isValidReceivedPath(name.normalized(QString::NormalizationForm_C))) {
            state.skipped++;
            close(fd);
            continue;
        }
        if (!S_ISDIR(st.st_mode)) {
            close(fd);
            fd = -1;
        }

        // Top-level names from different folders can coincide; later ones get a counter
        QString unique = name;
        for (int n = 2; topLevel.contains(unique.normalized(QString::NormalizationForm_C).toCaseFolded()); n++) {
            unique = nameWithCounter(name, n, S_ISDIR(st.st_mode));
        }
        topLevel.insert(unique.normalized(QString::NormalizationForm_C).toCaseFolded());

        LocalEntry base;
        base.rootPath = root;
        base.rootDevice = st.st_dev;
        base.rootInode = st.st_ino;
        if (!addEntry(state, base, unique, st, fd, 1)) {
            *errorCode = state.error;
            return false;
        }
    }

    if (state.skipped > 0) {
        qInfo() << "Clipboard: left" << state.skipped << "links, special files or unshareable names out of a file copy";
    }

    qint64 manifestBytes = 0;
    for (const ManifestEntry& entry : std::as_const(manifest->entries)) {
        manifestBytes += encodeManifestEntry(entry).size();
    }
    if (manifestBytes > k_MaxManifestBytes) {
        *errorCode = Error::TooLarge;
        return false;
    }

    return true;
}

EntryReader::~EntryReader()
{
    if (m_Fd >= 0) {
        close(m_Fd);
    }
}

bool EntryReader::open(const LocalEntry& entry, qint64 offset, qint64 length, QString* errorCode)
{
    if (entry.dir || offset < 0 || length < 0 || offset + length > entry.size) {
        *errorCode = Error::BadRequest;
        return false;
    }

    // Down from the copied item, each step relative to the last and never through a link; the
    // final open does not block on a FIFO swapped in for the file
    int fd = ::open(QFile::encodeName(entry.rootPath).constData(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) != 0 || st.st_dev != entry.rootDevice || st.st_ino != entry.rootInode) {
        *errorCode = fd < 0 && (errno == EACCES || errno == EPERM) ? Error::NotPermitted : Error::IoError;
        if (fd >= 0) {
            close(fd);
        }
        return false;
    }

    for (int i = 0; i < entry.components.size(); i++) {
        bool last = i == entry.components.size() - 1;
        int flags = last ? (O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)
                         : (O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        int next = openat(fd, entry.components[i].constData(), flags);
        close(fd);
        if (next < 0) {
            *errorCode = errno == EACCES || errno == EPERM ? Error::NotPermitted : Error::IoError;
            return false;
        }
        fd = next;
    }
    m_Fd = fd;

    // A path replaced after enumeration is a different file
    if (fstat(m_Fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_dev != entry.device || st.st_ino != entry.inode) {
        *errorCode = Error::IoError;
        return false;
    }

    // Reads block normally once the file is known to be the regular file that was enumerated
    fcntl(m_Fd, F_SETFL, fcntl(m_Fd, F_GETFL) & ~O_NONBLOCK);

    if (lseek(m_Fd, offset, SEEK_SET) != offset) {
        *errorCode = Error::IoError;
        return false;
    }

    m_Remaining = length;
    return true;
}

QByteArray EntryReader::read(qint64 maxBytes, QString* errorCode)
{
    qint64 want = std::min(maxBytes, m_Remaining);
    QByteArray buffer(want, Qt::Uninitialized);
    qint64 got = 0;
    while (got < want) {
        ssize_t n = ::read(m_Fd, buffer.data() + got, want - got);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            // Premature EOF means the file shrank since enumeration
            *errorCode = Error::IoError;
            return QByteArray();
        }
        got += n;
    }
    m_Remaining -= got;
    return buffer;
}

StagingRoot::~StagingRoot()
{
    abortFile();
    if (m_RootFd >= 0) {
        close(m_RootFd);
    }
}

bool StagingRoot::create(const QString& base, const QString& prefix)
{
    QByteArray baseNative = QFile::encodeName(base);
    if (!QDir().mkpath(base)) {
        return false;
    }
    chmod(baseNative.constData(), 0700);

    // The base must be a real directory owned by us, not a link planted in its place
    struct stat st;
    if (lstat(baseNative.constData(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != getuid()) {
        return false;
    }

    for (int attempt = 0; attempt < 8; attempt++) {
        QString name = QString("%1-%2").arg(prefix).arg(QRandomGenerator::system()->generate64(), 16, 16, QChar('0'));
        QString path = base + '/' + name;
        QByteArray native = QFile::encodeName(path);
        if (mkdir(native.constData(), 0700) != 0) {
            if (errno == EEXIST) {
                continue;
            }
            return false;
        }

        m_RootFd = ::open(native.constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (m_RootFd < 0) {
            return false;
        }
        m_Path = path;
        return true;
    }
    return false;
}

int StagingRoot::openParent(const QString& relativePath, QString* name)
{
    QStringList segments = relativePath.split('/');
    *name = segments.takeLast();

    int fd = dup(m_RootFd);
    for (const QString& segment : std::as_const(segments)) {
        int next = openat(fd, QFile::encodeName(segment).constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        close(fd);
        if (next < 0) {
            return -1;
        }
        fd = next;
    }
    return fd;
}

bool StagingRoot::makeDirectory(const QString& relativePath)
{
    QString name;
    int parent = openParent(relativePath, &name);
    if (parent < 0) {
        return false;
    }
    // The root itself is owner-only, so entries inside it take the user's usual permissions;
    // a Finder paste copies them as they are
    bool ok = mkdirat(parent, QFile::encodeName(name).constData(), 0777) == 0;
    close(parent);
    return ok;
}

bool StagingRoot::beginFile(const QString& relativePath)
{
    abortFile();

    QString name;
    int parent = openParent(relativePath, &name);
    if (parent < 0) {
        return false;
    }
    m_FileFd = openat(parent, QFile::encodeName(name).constData(),
                      O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0666);
    close(parent);
    return m_FileFd >= 0;
}

bool StagingRoot::writeFile(const QByteArray& data)
{
    qint64 written = 0;
    while (written < data.size()) {
        ssize_t n = ::write(m_FileFd, data.constData() + written, data.size() - written);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return false;
        }
        written += n;
    }
    return true;
}

bool StagingRoot::endFile(qint64 mtime)
{
    if (m_FileFd < 0) {
        return false;
    }

    if (mtime > 0) {
        struct timeval times[2] = { { static_cast<time_t>(mtime), 0 }, { static_cast<time_t>(mtime), 0 } };
        futimes(m_FileFd, times);
    }
    bool ok = close(m_FileFd) == 0;
    m_FileFd = -1;
    return ok;
}

void StagingRoot::abortFile()
{
    if (m_FileFd >= 0) {
        close(m_FileFd);
        m_FileFd = -1;
    }
}

void markReleased(const QString& rootPath, qint64 nowSecs)
{
    QFile marker(rootPath + ".released");
    if (marker.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        marker.write(QByteArray::number(nowSecs));
    }
}

static void removeTreeAt(int parentFd, const char* name)
{
    int fd = openat(parentFd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd >= 0) {
        DIR* dir = fdopendir(fd);
        if (dir != nullptr) {
            QList<QByteArray> children;
            while (struct dirent* entry = readdir(dir)) {
                if (strcmp(entry->d_name, ".") != 0 && strcmp(entry->d_name, "..") != 0) {
                    children.append(entry->d_name);
                }
            }
            for (const QByteArray& child : std::as_const(children)) {
                removeTreeAt(dirfd(dir), child.constData());
            }
            closedir(dir);
        }
        else {
            close(fd);
        }
        unlinkat(parentFd, name, AT_REMOVEDIR);
    }
    else {
        unlinkat(parentFd, name, 0);
    }
}

void removeTree(const QString& path)
{
    QString parent = path.left(path.lastIndexOf('/'));
    QString name = path.mid(path.lastIndexOf('/') + 1);
    int parentFd = ::open(QFile::encodeName(parent).constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (parentFd < 0) {
        return;
    }
    removeTreeAt(parentFd, QFile::encodeName(name).constData());
    close(parentFd);
}

void sweepStagingRoots(const QString& base, qint64 nowSecs, bool (*keep)(const QString& name))
{
    QDir dir(base);
    if (!dir.exists()) {
        return;
    }

    // Roots are directories; anything else here (markers, a Finder .DS_Store) is not one
    const QStringList roots = dir.entryList(QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot | QDir::NoSymLinks);
    const QStringList files = dir.entryList(QDir::Files | QDir::Hidden | QDir::System);
    QSet<QString> rootSet(roots.cbegin(), roots.cend());

    for (const QString& name : files) {
        // A marker whose root is gone has nothing left to protect
        if (name.endsWith(".released") && !rootSet.contains(name.chopped(9))) {
            QFile::remove(dir.filePath(name));
        }
    }

    for (const QString& name : roots) {
        if (keep(name)) {
            continue;
        }

        QString rootPath = dir.filePath(name);
        QFile marker(rootPath + ".released");
        bool ok = false;
        qint64 releasedAt = 0;
        if (marker.open(QIODevice::ReadOnly)) {
            releasedAt = marker.readAll().trimmed().toLongLong(&ok);
        }

        if (!ok) {
            // No reliable release time: start its hour now
            markReleased(rootPath, nowSecs);
        }
        else if (nowSecs - releasedAt > 3600) {
            removeTree(rootPath);
            QFile::remove(rootPath + ".released");
        }
    }
}

}
