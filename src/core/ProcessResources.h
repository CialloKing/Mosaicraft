#pragma once

#include <cstdint>

namespace mosaicraft
{
unsigned cpuLimit(int requested = 0);
unsigned cpuWorkers(uint64_t jobs, int requested = 0);
void configureOpenCvScheduling();

class CpuActivity
{
public:
    CpuActivity();
    ~CpuActivity();
    CpuActivity(const CpuActivity &) = delete;
    CpuActivity &operator=(const CpuActivity &) = delete;

    static bool onWorker();
    // 仅独立任务能把空闲配额交给内部线程池；嵌套任务沿用当前执行位。
    unsigned expand(unsigned desired);

private:
    unsigned m_extra = 0;
};
}
