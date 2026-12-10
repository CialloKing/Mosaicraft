#pragma once

namespace mosaicraft
{
unsigned cpuLimit(int requested = 0);
void configureOpenCvScheduling();

class CpuActivity
{
public:
    CpuActivity();
    ~CpuActivity();
    CpuActivity(const CpuActivity &) = delete;
    CpuActivity &operator=(const CpuActivity &) = delete;

    static bool onWorker();
};
}
