#pragma once

#include <QObject>
#include <QTimer>

// System resource monitor: CPU utilization / memory usage / GPU utilization (system-wide).
// Sampling costs microseconds, so it runs directly on the UI thread on a timer.
class SysMonitor : public QObject {
    Q_OBJECT
public:
    explicit SysMonitor(QObject * parent = nullptr);
    void start(int intervalMs = 2000);
    void stop();

signals:
    // gpuPercent is -1 when unavailable (non-Apple GPU / unsupported driver)
    void statsUpdated(double cpuPercent, double memPercent, int gpuPercent);

private:
    void sample();

    QTimer m_timer;
    bool    m_hasPrevCpu = false;
    uint64_t m_prevCpuUser = 0;
    uint64_t m_prevCpuSystem = 0;
    uint64_t m_prevCpuIdle = 0;
    uint64_t m_prevCpuNice = 0;
};
