#pragma once

#include <QByteArray>
#include <QHash>
#include <QStringList>

// The Mac's general pasteboard in terms of the channel's canonical formats. Reading the change
// count and the types never raises macOS's paste-privacy alert; reading contents can.
// Everything here may block (a lazily provided source, a privacy prompt), so only the
// clipboard worker thread reads or writes contents; the SDL thread uses changeCount() and
// inspect() only.
namespace Pasteboard
{
    qint64 changeCount();

    struct Snapshot
    {
        qint64 changeCount = -1;

        // Canonical formats the current contents can be read as. When files are present only
        // "files" is listed: a file copy's extra types (its name as text, its icon) are not
        // what a paste on the host expects.
        QStringList formats;

        // Marked concealed (passwords) or transient: never announced
        bool sensitive = false;
    };

    Snapshot inspect();

    // Reads one canonical format. Text is UTF-8 with LF line endings; images come out as PNG.
    bool read(const QString& mime, qint64 maxBytes, QByteArray* data);

    // Absolute paths of the file URLs on the pasteboard
    QStringList filePaths();

    // Replaces the contents with the given canonical formats (PNG is also offered as TIFF) and
    // returns the new change count
    qint64 write(const QHash<QString, QByteArray>& formats);

    // Replaces the contents with file URLs and returns the new change count
    qint64 writeFiles(const QStringList& paths);

    // macOS 15.4+ lets the user deny programmatic pasteboard reads for an app
    bool readsDenied();

    void revealInFinder(const QStringList& paths);

    // Keeps App Nap from throttling a transfer while the stream window is hidden
    void* beginTransferActivity();
    void endTransferActivity(void* activity);
}
