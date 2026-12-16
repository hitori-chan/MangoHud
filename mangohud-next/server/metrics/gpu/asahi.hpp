// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include <cstdint>

#include "gpu.hpp"
#include "hwmon.hpp"
#include "fdinfo.hpp"

// The Apple silicon GPU (the asahi driver): the load and memory from DRM fdinfo, the GPU's and the CPU's temperatures
// from the SMC's sensors, which name them by label, and the GPU's power from the driver's own hwmon under the DRM
// device (energy1_input, as xe's): the GPU firmware's measure, its rails only. The GPU shares the die with the CPU, so
// it reports as an APU and gives the CPU row its temperature.
class Asahi : public GPU, private Hwmon, public FDInfo {
private:
    const std::vector<hwmon_sensor> sensors = {
        { "temp",     "temp\\d+_input", "GPU Temperature" },
        { "cpu_temp", "temp\\d+_input", "CPU Temperature" }
    };

    // each process's fragment and compute time at the last update, by DRM client: the fds the HUD reads change as a
    // program opens and closes its devices, and a client's time counts from its second read
    std::map<pid_t, std::map<std::string, uint64_t>> previous_gpu_times;

    // the driver's hwmon (a kernel without it has none: no power then)
    HwmonBase energy_hwmon;
    const std::vector<hwmon_sensor> energy_sensors = {
        { "energy", "energy1_input", "" }
    };
    uint64_t previous_energy = 0;

protected:
    void pre_poll_overrides() override;
    // One read an update: a read of fdinfo walks every GEM object of the
    // process (drm_show_memory_stats) and the sensors are SMC calls. Read 40
    // times a second they took 2.7 % of Cyberpunk 2077's CPU at its CPU floor;
    // the engine times and memory are counters, so the load over the update
    // is the same from one read.
    size_t samples_per_update() const override { return 1; }

public:
    Asahi(
        const std::string& drm_node, const std::string& pci_dev,
        uint16_t vendor_id, uint16_t device_id
    );

    // System-related functions
    float get_vram_used()   override;
    int  get_temperature()  override;
    bool get_is_apu()       override { return true; }
    int  get_apu_cpu_temp() override;
    float get_power_usage() override;

    // Process-related functions
    int     get_process_load(pid_t pid)         override;
    float   get_process_vram_used(pid_t pid)    override;
};
