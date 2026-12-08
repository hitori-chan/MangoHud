#include <algorithm>
#include <filesystem>
#include <vector>
#include <fstream>
#include <set>
#include <spdlog/spdlog.h>
#include "fdinfo.hpp"

namespace fs = std::filesystem;
using namespace std::chrono_literals;

FDInfoBase::FDInfoBase(const std::string& drm_node, const pid_t pid) : drm_node(drm_node), pid(pid) {
    card_node = get_card_node();
    init();
}

void FDInfoBase::init()
{
    std::set<std::string> before = std::move(client_ids);
    client_ids.clear();
    fds_streams.clear();
    fds_data.clear();

    open_fds(find_fds());

    rescan_after = client_ids != before ? 1s : std::min<std::chrono::seconds>(rescan_after * 2, 10s);
    lost = false;
    last_init = std::chrono::steady_clock::now();
}

void FDInfoBase::poll() {
    // some games open handles to gpus later in the game,
    // so we need to constantly re-check for new fds
    if (lost || std::chrono::steady_clock::now() - last_init >= rescan_after)
        init();

    for (size_t i = 0; i < fds_streams.size(); i++) {
        fds_streams[i].clear();
        fds_streams[i].seekg(0);

        fdinfo_data data;
        for (std::string line; std::getline(fds_streams[i], line);) {
            auto colon = line.find(":");
            if (colon == std::string::npos || line.size() < colon + 2)
                continue;
            data[line.substr(0, colon)] = line.substr(colon + 2);
        }

        // a closed fd's fdinfo reads nothing, a reused number's another client: its last values stay until the
        // next poll looks again
        if (data["drm-client-id"] != fds_data[i]["drm-client-id"]) {
            lost = true;
            continue;
        }
        fds_data[i] = std::move(data);
    }
}

std::vector<std::string> FDInfoBase::find_fds() {
    std::error_code ec;
    std::string dir = "/proc/" + std::to_string(pid) + "/fd";
    fs::path path = dir;

    SPDLOG_TRACE("fd_dir = {}", dir);

    std::vector<std::string> fds;

    try {
        std::error_code iterator_ec;
        for (fs::directory_iterator it(path, iterator_ec), end;
             !iterator_ec && it != end; it.increment(iterator_ec)) {
            const auto& entry = *it;
            if (!entry.is_symlink(ec))
                continue;

            std::filesystem::path link;

            try {
                link = fs::read_symlink(entry, ec);
                if (ec)
                    continue;
            } catch(const std::filesystem::filesystem_error& ex) {
                SPDLOG_TRACE("{}", ex.what());
                continue;
            }

            // comparison to both renderD* and card* is required because
            // for some reason supertuxkart opens /dev/dri/card and not renderD
            // inside podman container.
            if (link.filename() != drm_node && link.filename() != card_node)
                continue;

            fds.push_back(entry.path().filename());
        }
        if (iterator_ec)
            SPDLOG_DEBUG("Failed to iterate {}: {}", fs::path(path).string(), iterator_ec.message());
    } catch (const std::filesystem::filesystem_error& ex) {
        SPDLOG_TRACE("failed to iterate {}: {}", path.string(), ex.what());
    }

    return fds;
}

void FDInfoBase::open_fds(const std::vector<std::string>& fds) {
    // set of unique ids, dont open fds which contain
    // existing ids, because they will contain same data 
    size_t total = 0;

    for (const std::string& fd: fds) {
        fs::path p = "/proc/" + std::to_string(pid) + "/fdinfo/" + fd;

        std::ifstream file(p);

        if (!file.is_open()) {
            SPDLOG_TRACE("failed to open \"{}\"", p.string());
            continue;
        }

        for (std::string line; std::getline(file, line);) {
            std::string key = line.substr(0, line.find(":"));
            std::string val = line.substr(key.length() + 2);

            if (key != "drm-client-id" || client_ids.find(val) != client_ids.end())
                continue;

            total += 1;
            client_ids.insert(val);

            fds_streams.push_back(std::move(file));
            fds_data.push_back({{key, val}});
            break;
        }
    }

    SPDLOG_TRACE("Received {} ids, opened {} unique ids", fds.size(), total);
}

std::string FDInfoBase::get_card_node() {
    std::error_code ec;
    const std::string device = "/sys/class/drm/" + drm_node + "/device/drm";

    if (!std::filesystem::exists(device, ec)) {
        SPDLOG_DEBUG("drm dir doesn't exist for {}", drm_node);
        return "";
    }

    // Find first dir which starts with name "card"
    std::error_code iterator_ec;
    for (fs::directory_iterator it(device, iterator_ec), end;
         !iterator_ec && it != end; it.increment(iterator_ec)) {
        const auto& entry = *it;
        std::filesystem::path path = entry.path();

        if (path.filename().string().substr(0, 4) == "card") {
            const std::string filename = path.filename();
            SPDLOG_DEBUG("found card node for {}: {}", drm_node, filename);
            return filename;
        }
    }
    if (iterator_ec)
        SPDLOG_DEBUG("Failed to iterate {}: {}", fs::path(device).string(), iterator_ec.message());

    SPDLOG_DEBUG("didn't find card node for {}", drm_node);
    return "";
}

void FDInfoWrapper::add_pid(pid_t pid) {
    std::unique_lock lock(pids_mutex);

    if (pids.find(pid) == pids.end()) {
        SPDLOG_DEBUG("adding pid {} to fdinfo", pid);
        pids.try_emplace(pid, FDInfoBase(drm_node, pid));
    }
}

void FDInfoWrapper::poll_all() {
    std::error_code ec;
    std::unique_lock lock(pids_mutex);
    std::set<pid_t> pids_to_delete;

    for (auto& p : pids) {
        pid_t pid = p.first;
        FDInfoBase* data = &p.second;

        SPDLOG_TRACE("polling pid {}", pid);

        if (!std::filesystem::exists("/proc/" + std::to_string(pid), ec))
            pids_to_delete.insert(pid);
        else
            data->poll();
    }

    for (const auto& p : pids_to_delete) {
        SPDLOG_TRACE("deleting pid {}", p);
        pids.erase(p);
    }
}

float FDInfoWrapper::get_memory_used(pid_t pid, const std::string& key) {
    float total = 0;

    if (pids.find(pid) == pids.end())
        return 0.f;

    FDInfoBase& p = pids.at(pid);

    for (const auto& fd : p.fds_data) {
        if (fd.find(key) == fd.end())
            continue;

        std::string used = fd.at(key);

        if (used.empty())
            continue;

        float val = static_cast<float>(std::stoull(used));

        if (used.find("KiB") != std::string::npos)
            val /= 1024.f * 1024.f;
        else if (used.find("MiB") != std::string::npos)
            val /= 1024.f;

        total += val;
    }

    return total;
}

uint64_t FDInfoWrapper::get_gpu_time(pid_t pid, const std::string& key) {
    uint64_t total = 0;

    if (pids.find(pid) == pids.end())
        return 0;

    FDInfoBase& p = pids.at(pid);

    for (const auto& fd : p.fds_data) {
        if (fd.find(key) == fd.end())
            continue;

        std::string time = fd.at(key);

        if (time.empty())
            continue;

        total += std::stoull(time);
    }

    return total;
}

FDInfo::FDInfo(const std::string& drm_node) : fdinfo(FDInfoWrapper(drm_node)) {}
