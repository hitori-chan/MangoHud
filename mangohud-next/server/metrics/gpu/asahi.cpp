// SPDX-License-Identifier: GPL-2.0-only
#include "asahi.hpp"
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <mutex>

Asahi::Asahi(
    const std::string& drm_node, const std::string& pci_dev,
    uint16_t vendor_id, uint16_t device_id
) : GPU(drm_node, pci_dev, vendor_id, device_id, "gpu-asahi"), FDInfo(drm_node) {
    hwmon.base_dir = hwmon.find_hwmon_dir_by_name("macsmc_hwmon");
    hwmon.setup(sensors, drm_node);
    energy_hwmon.setup(energy_sensors, drm_node);
}

void Asahi::pre_poll_overrides() {
    hwmon.poll_sensors();
    energy_hwmon.poll_sensors();
    fdinfo.poll_all();
}

int Asahi::get_temperature() {
    return std::round(hwmon.get_sensor_value("temp") / 1000.f);
}

int Asahi::get_apu_cpu_temp() {
    return std::round(hwmon.get_sensor_value("cpu_temp") / 1000.f);
}

// W over the last update, from the energy's uJ
float Asahi::get_power_usage() {
    if (!energy_hwmon.is_open("energy"))
        return 0.f;

    uint64_t energy = energy_hwmon.get_sensor_value("energy");
    uint64_t previous = previous_energy;
    previous_energy = energy;

    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(delta_time_ns).count();
    if (!previous || energy < previous || ms <= 0)
        return 0.f;

    return (energy - previous) / 1000.f / ms;
}

int Asahi::get_process_load(pid_t pid) {
    std::map<std::string, uint64_t> now;
    uint64_t delta_gpu_time = 0;

    {
        std::lock_guard lock(fdinfo.pids_mutex);
        const auto it = fdinfo.pids.find(pid);
        if (it == fdinfo.pids.end()) {
            previous_gpu_times.erase(pid);
            return 0;
        }

        const auto& previous = previous_gpu_times[pid];
        for (const auto& fd : it->second.fds_data) {
            const auto id = fd.find("drm-client-id");
            if (id == fd.end())
                continue;

            // The vertex time overlaps the fragment time of the same frame: the fragment and compute engines alone.
            uint64_t t = 0;
            for (const char* key : {"drm-engine-fragment", "drm-engine-compute"}) {
                const auto v = fd.find(key);
                if (v != fd.end())
                    t += std::strtoull(v->second.c_str(), nullptr, 10);
            }

            now[id->second] = t;
            const auto p = previous.find(id->second);
            if (p != previous.end() && t >= p->second)
                delta_gpu_time += t - p->second;
        }
    }

    previous_gpu_times[pid] = std::move(now);

    float result = static_cast<float>(delta_gpu_time) / delta_time_ns.count() * 100;

    if (result > 100.f)
        result = 100.f;

    return std::round(result);
}

// The memory is shared with the CPU, so the driver keeps no total: what the
// processes the HUD follows have allocated.
float Asahi::get_vram_used() {
    float total = 0.f;

    std::lock_guard lock(fdinfo.pids_mutex);
    for (const auto& [pid, p] : fdinfo.pids)
        total += fdinfo.get_memory_used(pid, "drm-total-memory");

    return total;
}

float Asahi::get_process_vram_used(pid_t pid) {
    return fdinfo.get_memory_used(pid, "drm-total-memory");
}
