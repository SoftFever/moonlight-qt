#pragma once

#include <QSettings>
#include <QVector>

class NvApp
{
public:
    NvApp() {}
    explicit NvApp(QSettings& settings);

    bool operator==(const NvApp& other) const
    {
        return id == other.id &&
                name == other.name &&
                hdrSupported == other.hdrSupported &&
                isAppCollectorGame == other.isAppCollectorGame &&
                hidden == other.hidden &&
                directLaunch == other.directLaunch;
    }

    bool operator!=(const NvApp& other) const
    {
        return !operator==(other);
    }

    bool isInitialized()
    {
        // We use isNull() instead of isEmpty() here because we want
        // to detect cases where the name is unassigned, not empty.
        return id != 0 && !name.isNull();
    }

    void
    serialize(QSettings& settings) const;

    // The app a computer opens when it is clicked: its first visible Direct Launch app,
    // or else its first visible app titled "Desktop". Returns -1 if it has neither.
    static int defaultAppIndex(const QVector<NvApp>& apps);

    // The app a command line names: the first app with exactly that title, or else the
    // first whose title matches ignoring case. Returns -1 if none matches.
    static int indexForName(const QVector<NvApp>& apps, const QString& name);

    int id = 0;
    QString name;
    bool hdrSupported = false;
    bool isAppCollectorGame = false;
    bool hidden = false;
    bool directLaunch = false;
};

Q_DECLARE_METATYPE(NvApp)
