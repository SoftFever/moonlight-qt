#pragma once

#include <QElapsedTimer>
#include <QMutex>
#include <QWaitCondition>

// Counts the host-list saves that were requested and how far the written ones reach, so a
// caller can wait until everything requested so far is on disk. Its mutex is a leaf lock:
// nothing else is acquired while it is held.
class HostSaveTracker
{
public:
    // Records a save request and returns the number of requests so far
    quint64 request()
    {
        QMutexLocker locker(&m_Mutex);
        return ++m_Requested;
    }

    quint64 requested() const
    {
        QMutexLocker locker(&m_Mutex);
        return m_Requested;
    }

    // Records that every request up to savedUpTo has been written
    void complete(quint64 savedUpTo)
    {
        QMutexLocker locker(&m_Mutex);
        if (savedUpTo > m_Completed) {
            m_Completed = savedUpTo;
        }
        m_Condition.wakeAll();
    }

    // Returns true once every request up to target has been written, or false if
    // timeoutMs passes first
    bool waitUntilSaved(quint64 target, int timeoutMs)
    {
        QElapsedTimer timer;
        timer.start();

        QMutexLocker locker(&m_Mutex);
        while (m_Completed < target) {
            qint64 remainingMs = timeoutMs - timer.elapsed();
            if (remainingMs <= 0) {
                return false;
            }
            m_Condition.wait(&m_Mutex, static_cast<unsigned long>(remainingMs));
        }
        return true;
    }

private:
    mutable QMutex m_Mutex;
    QWaitCondition m_Condition;
    quint64 m_Requested = 0;
    quint64 m_Completed = 0;
};
