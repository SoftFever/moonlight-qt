#pragma once

#include "backend/computermanager.h"
#include "streaming/session.h"

#include <QAbstractListModel>
#include <QVector>

class ComputerModel : public QAbstractListModel
{
    Q_OBJECT

    enum Roles
    {
        NameRole = Qt::UserRole,
        OnlineRole,
        PairedRole,
        BusyRole,
        WakeableRole,
        StatusUnknownRole,
        ServerSupportedRole,
        DetailsRole,
        UuidRole
    };

public:
    explicit ComputerModel(QObject* object = nullptr);

    // Must be called before any QAbstractListModel functions
    Q_INVOKABLE void initialize(ComputerManager* computerManager);

    QVariant data(const QModelIndex &index, int role) const override;

    int rowCount(const QModelIndex &parent) const override;

    virtual QHash<int, QByteArray> roleNames() const override;

    Q_INVOKABLE void deleteComputer(QString uuid);

    Q_INVOKABLE QString generatePinString();

    Q_INVOKABLE void pairComputer(int computerIndex, QString pin);

    Q_INVOKABLE void testConnectionForComputer(int computerIndex);

    Q_INVOKABLE void wakeComputer(int computerIndex);

    Q_INVOKABLE void renameComputer(QString uuid, QString name);

    Q_INVOKABLE Session* createSessionForCurrentGame(int computerIndex);

    // Brings forward the stream that is open for the computer, whatever its status, and
    // returns true; returns false if no stream is open for it.
    Q_INVOKABLE bool showOpenStream(int computerIndex);

    // Opens the computer's Direct Launch app, or else its Desktop app, in a new stream
    // window. Returns false if it has neither. Call showOpenStream() first.
    Q_INVOKABLE bool streamDefaultApp(int computerIndex);

signals:
    void pairingCompleted(QVariant error);
    void connectionTestCompleted(int result, QString blockedPorts);

private slots:
    void handleComputerStateChanged(QSharedPointer<NvComputer> computer);

    void handlePairingCompleted(QSharedPointer<NvComputer> computer, QString error);

private:
    QVector<QSharedPointer<NvComputer>> m_Computers;
    ComputerManager* m_ComputerManager;
    QString m_PairingComputerUuid;
};
