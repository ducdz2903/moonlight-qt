#pragma once

#include <QMutex>
#include <QString>
#include <QThread>
#include <QWaitCondition>

class NvComputer;

// Keeps a local folder in sync with the host's configured sync folder
// while a stream is running. Runs on its own thread and checks both sides
// every few seconds, using the state saved after the last successful sync
// to tell edits, new files and deletions apart.
//
// Rules:
// - A file changed or created on one side is copied to the other side.
// - A file deleted on one side is moved to .moonlight-sync-trash on the
//   other side (never permanently deleted).
// - If both sides changed, the older copy is renamed to
//   "name (conflict <side> <time>).ext" and both are kept.
// - On the first sync nothing is deleted; files only on one side are copied.
class FolderSync : public QThread
{
public:
    FolderSync(NvComputer* computer, QString localRoot);

    // Stops the sync thread and waits for the current operation to finish
    ~FolderSync() override;

protected:
    void run() override;

private:
    bool sleepUnlessStopped(int ms);

    NvComputer* m_Computer;
    QString m_LocalRoot;
    QMutex m_Mutex;
    QWaitCondition m_StopCondition;
    bool m_Stop;
};
