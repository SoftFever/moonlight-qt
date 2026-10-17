#pragma once

#include "protocol.h"

#include <QHash>
#include <QList>

#include <sys/types.h>

namespace Clipboard
{
    // Checks a path received in a peer's manifest against the containment rules: relative,
    // '/'-separated UTF-8 with no empty, '.' or '..' segments, no control characters, no
    // backslash, ':' or drive/UNC forms, no Windows reserved names, no trailing dot or space,
    // segments of at most 255 bytes, at most 64 levels and 4096 bytes in total.
    bool isValidReceivedPath(const QString& path);

    // name with a " (n)" counter (before a file's extension), shortened as needed so the
    // result stays within the 255-byte segment limit
    QString nameWithCounter(const QString& name, int n, bool dir);

    // Renames received entries that would collide after case folding and NFC normalisation
    // (the Mac's default volumes are case-insensitive) with a " (n)" suffix, and carries a
    // renamed directory's new name over to everything inside it. Directories must come before
    // their contents.
    class ReceivedPathMapper
    {
    public:
        // Returns the path to create, or an empty string when the entry's parent was never seen
        QString map(const QString& path, bool dir);

    private:
        static QString key(const QString& path);

        QHash<QString, QString> m_Directories; // received directory path -> mapped path
        QHash<QString, int> m_Taken;           // key(mapped path) -> 1
    };

    // One local entry of a manifest this client serves. It is reached again the way it was
    // enumerated: from the copied item (rootPath, checked against its recorded identity) down
    // through its components, each opened relative to its parent without following links.
    struct LocalEntry
    {
        QString rootPath;
        dev_t rootDevice = 0;
        ino_t rootInode = 0;
        QList<QByteArray> components;
        bool dir = false;
        qint64 size = 0;
        dev_t device = 0;
        ino_t inode = 0;
    };

    struct LocalManifest
    {
        QList<ManifestEntry> entries;
        QList<LocalEntry> local;
        qint64 fileCount = 0;
        qint64 totalBytes = 0;
    };

    // Walks the given files and folders (bundles included, as folders) from opened directory
    // handles without following links; links, special files and names a receiver must refuse
    // are left out. Fails with an error code (too_large, io_error, not_permitted) when a limit is
    // exceeded or the walk fails.
    bool buildManifest(const QStringList& roots, qint64 maxTransferSize, LocalManifest* manifest, QString* errorCode);

    // Reads exactly length bytes at offset from a manifest entry, refusing a file that is not
    // the one recorded at enumeration (a replaced file or directory, a link, a FIFO: nothing is
    // opened in a way that could block). A short read is io_error.
    class EntryReader
    {
    public:
        ~EntryReader();

        bool open(const LocalEntry& entry, qint64 offset, qint64 length, QString* errorCode);

        // Next chunk of at most maxBytes; empty with *errorCode set on failure
        QByteArray read(qint64 maxBytes, QString* errorCode);

        qint64 remaining() const { return m_Remaining; }

    private:
        int m_Fd = -1;
        qint64 m_Remaining = 0;
    };

    // A private directory that received files are written into. The directory is created
    // with owner-only permissions and every entry is created relative to an opened directory
    // without following links, so nothing outside the root can be written through it.
    class StagingRoot
    {
    public:
        ~StagingRoot();

        // Creates <base>/<prefix>-<random>/ (base is created 0700 when missing)
        bool create(const QString& base, const QString& prefix);
        QString path() const { return m_Path; }

        bool makeDirectory(const QString& relativePath);
        bool beginFile(const QString& relativePath);
        bool writeFile(const QByteArray& data);
        bool endFile(qint64 mtime);
        void abortFile();

    private:
        int openParent(const QString& relativePath, QString* name);

        QString m_Path;
        int m_RootFd = -1;
        int m_FileFd = -1;
    };

    // Retention markers sit beside each root as <root>.released and hold the release time
    void markReleased(const QString& rootPath, qint64 nowSecs);

    // Deletes the roots under base whose marker is more than an hour old and adopts unmarked
    // roots as released now. Only roots for which keep() returns false are considered.
    void sweepStagingRoots(const QString& base, qint64 nowSecs, bool (*keep)(const QString& name));

    // Removes a directory tree without following links
    void removeTree(const QString& path);
}
