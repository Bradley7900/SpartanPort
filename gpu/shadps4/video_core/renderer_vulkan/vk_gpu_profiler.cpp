// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstdlib>

#include "video_core/renderer_vulkan/vk_gpu_profiler.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

#ifdef __linux__
#include <dirent.h>
#include <unistd.h>
#include <fstream>
#include <map>
#include <string>
#include <vector>
#endif

namespace {
#ifdef __linux__
// spartanport profiling build: CPU use per thread since the last call, from /proc/self/task.
// Printed with the GPU profile every 5 s; "% core" = 100 means one core fully busy.
void PrintThreadCpu() {
    static std::map<int, unsigned long long> last_ticks;
    // schedstat field 2: ns the thread was runnable but waited for a core (CPU contention).
    static std::map<int, unsigned long long> last_wait;
    std::map<int, unsigned long long> wait_now;
    // /proc/stat: whole machine, so other programs (browser, Discord) show up too.
    static unsigned long long last_busy = 0, last_all = 0;
    static auto last_time = std::chrono::steady_clock::now();
    static const double hz = double(sysconf(_SC_CLK_TCK));
    const auto now = std::chrono::steady_clock::now();
    const double secs = std::chrono::duration<double>(now - last_time).count();
    last_time = now;
    struct Row { double pct; int tid; std::string name; double wait; };
    std::vector<Row> rows;
    std::map<int, unsigned long long> ticks_now;
    double total = 0;
    DIR* dir = opendir("/proc/self/task");
    if (!dir) return;
    while (const dirent* e = readdir(dir)) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        const int tid = std::atoi(e->d_name);
        const std::string base = std::string("/proc/self/task/") + e->d_name;
        std::ifstream stat_file(base + "/stat");
        std::string line;
        if (!std::getline(stat_file, line)) continue;
        const auto close = line.rfind(')');
        if (close == std::string::npos) continue;
        // Fields after "(comm)": state is field 3, utime 14, stime 15.
        const char* p = line.c_str() + close + 2;
        unsigned long long utime = 0, stime = 0;
        int field = 3;
        while (*p && field < 14) { if (*p++ == ' ') ++field; }
        if (std::sscanf(p, "%llu %llu", &utime, &stime) != 2) continue;
        const unsigned long long ticks = utime + stime;
        ticks_now[tid] = ticks;
        const auto it = last_ticks.find(tid);
        const unsigned long long before = it == last_ticks.end() ? ticks : it->second;
        const double pct = secs > 0 ? double(ticks - before) / hz / secs * 100.0 : 0;
        total += pct;
        double wait = 0;
        {
            std::ifstream sched_file(base + "/schedstat");
            unsigned long long run_ns = 0, wait_ns = 0;
            if (sched_file >> run_ns >> wait_ns) {
                wait_now[tid] = wait_ns;
                const auto w = last_wait.find(tid);
                if (w != last_wait.end() && secs > 0 && wait_ns >= w->second) {
                    wait = double(wait_ns - w->second) / 1e9 / secs * 100.0;
                }
            }
        }
        std::ifstream comm_file(base + "/comm");
        std::string name;
        std::getline(comm_file, name);
        rows.push_back({pct, tid, name, wait});
    }
    closedir(dir);
    last_ticks.swap(ticks_now);
    last_wait.swap(wait_now);
    double machine = -1;
    {
        std::ifstream proc_stat("/proc/stat");
        std::string cpu;
        unsigned long long v[10] = {};
        if (proc_stat >> cpu && cpu == "cpu") {
            for (auto& x : v) proc_stat >> x;
            // idle = idle + iowait; steal/guest are not counted as busy here.
            const unsigned long long all = v[0] + v[1] + v[2] + v[3] + v[4] + v[5] + v[6];
            const unsigned long long busy = all - v[3] - v[4];
            if (last_all && all > last_all) {
                machine = double(busy - last_busy) / double(all - last_all) *
                          double(sysconf(_SC_NPROCESSORS_ONLN)) * 100.0;
            }
            last_all = all;
            last_busy = busy;
        }
    }
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.pct > b.pct; });
    std::printf("Thread CPU: %.0f%% of one core in total over %.1f s, %zu threads", total, secs,
                rows.size());
    if (machine >= 0) {
        std::printf("; whole machine %.0f%% of %ld cores (other programs %.0f%%)", machine,
                    sysconf(_SC_NPROCESSORS_ONLN), std::max(0.0, machine - total));
    }
    std::printf("\n");
    // "waited" = time the thread was ready to run but every core was taken.
    for (size_t i = 0; i < rows.size() && i < 12; ++i) {
        if (rows[i].pct < 1.0) break;
        std::printf("  %5.1f%% core  %-16s tid %d, waited for a core %.1f%%\n", rows[i].pct,
                    rows[i].name.c_str(), rows[i].tid, rows[i].wait);
    }
}
#else
void PrintThreadCpu() {}
#endif
} // namespace

namespace Vulkan {

void GpuProfiler::Init(const Instance& instance, Scheduler& scheduler) {
    const char* env = std::getenv("SPARTAN_GPU_PROFILE");
    if ((env && env[0] == '0') || Get()) { // profiling build: on unless =0
        return;
    }
    instance_ptr.store(new GpuProfiler(instance, scheduler), std::memory_order_release);
}

GpuProfiler::GpuProfiler(const Instance& instance, Scheduler& scheduler_)
    : device{instance.GetDevice()}, scheduler{scheduler_} {
    const vk::QueryPoolCreateInfo info = {
        .queryType = vk::QueryType::eTimestamp,
        .queryCount = NumSlices * SliceQueries,
    };
    pool = Check<"create timestamp query pool">(device.createQueryPoolUnique(info));
    device.resetQueryPool(*pool, 0, NumSlices * SliceQueries);
    period_ns = instance.GetPhysicalDevice().getProperties().limits.timestampPeriod;
    for (auto& k : keys) {
        k.reserve(SliceQueries);
    }
    std::printf("GPU profile: on (timestamp period %.2f ns)\n", period_ns);
}

void GpuProfiler::WriteTimestamp(u64 key) {
    if (paused || used[slice] + 1 >= SliceQueries) {
        return; // the frame's slice is full: the rest of the frame goes to the last label
    }
    // Outside render passes: radv_CmdWriteTimestamp2 crashed inside some. Marks sit where a
    // pass, dispatch or submission ends anyway.
    scheduler.EndRendering();
    const u32 query = slice * SliceQueries + used[slice]++;
    keys[slice].push_back(key);
    current = key;
    scheduler.Record([pool = *pool, query](vk::CommandBuffer cmdbuf) {
        cmdbuf.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, pool, query);
    });
}

void GpuProfiler::BeginFrame() {
    ++cpu_frames;
    // Close the frame: one more timestamp without a label.
    if (!paused && used[slice] > 0 && used[slice] < SliceQueries) {
        scheduler.EndRendering();
        const u32 query = slice * SliceQueries + used[slice]++;
        scheduler.Record([pool = *pool, query](vk::CommandBuffer cmdbuf) {
            cmdbuf.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, pool, query);
        });
        pending[slice] = true;
        ticks[slice] = scheduler.CurrentTick();
    }
    // The oldest slice, four frames back. While the GPU has not finished it (or its command
    // buffer is not even submitted), its queries can be neither read nor reset: skip this
    // frame's timestamps instead of waiting, which deadlocked during video playback.
    const u32 next = (slice + 1) % NumSlices;
    paused = pending[next] && !scheduler.IsFree(ticks[next]);
    if (paused) {
        Print();
        return;
    }
    slice = next;
    if (pending[slice]) {
        Collect(slice);
    }
    if (used[slice]) {
        device.resetQueryPool(*pool, slice * SliceQueries, used[slice]);
    }
    used[slice] = 0;
    keys[slice].clear();
    pending[slice] = false;
    Print();
}

void GpuProfiler::Collect(u32 which) {
    const u32 count = used[which];
    std::vector<u64> stamps(count);
    // BeginFrame only collects a slice the GPU has finished, so the results are there.
    const auto result = device.getQueryPoolResults(
        *pool, which * SliceQueries, count, count * sizeof(u64), stamps.data(), sizeof(u64),
        vk::QueryResultFlagBits::e64);
    if (result != vk::Result::eSuccess) {
        return;
    }
    for (u32 i = 0; i + 1 < count; ++i) {
        const double ms = double(stamps[i + 1] - stamps[i]) * period_ns / 1e6;
        auto& total = totals[keys[which][i]];
        total.ms += ms;
        ++total.segments;
    }
    ++frames;
}

void GpuProfiler::Print() {
    const auto now = std::chrono::steady_clock::now();
    if (now - window < std::chrono::seconds(5) || frames == 0) {
        return;
    }
    window = now;
    PrintThreadCpu();
    std::vector<std::pair<u64, Total>> sorted(totals.begin(), totals.end());
    std::ranges::sort(sorted, [](const auto& a, const auto& b) { return a.second.ms > b.second.ms; });
    double sum = 0;
    for (const auto& [key, total] : sorted) {
        sum += total.ms;
    }
    std::printf("GPU profile: %.2f ms/frame over %llu frames, %zu labels\n", sum / frames,
                static_cast<unsigned long long>(frames), sorted.size());
    for (size_t i = 0; i < sorted.size(); ++i) {
        const auto& [key, total] = sorted[i];
        // Keep the FG breakdown even when its small stages are outside the top passes.
        if (i >= 30 && !described[key].starts_with("FG ")) continue;
        const auto dc = draw_counts.find(key);
        const double cf = double(std::max<u64>(cpu_frames, 1));
        std::printf("  %6.3f ms/frame %5.1f/frame  %s  | draws %.1f/frame, %.1fk verts/frame\n",
                    total.ms / frames, double(total.segments) / frames, described[key].c_str(),
                    dc != draw_counts.end() ? double(dc->second.draws) / cf : 0.0,
                    dc != draw_counts.end() ? double(dc->second.vertices) / cf / 1000.0 : 0.0);
    }
    totals.clear();
    draw_counts.clear();
    cpu_frames = 0;
    frames = 0;
}

} // namespace Vulkan
