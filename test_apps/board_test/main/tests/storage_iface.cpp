/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: CC0-1.0
 *
 * Storage: FileSystemIface (brookesia_hal_adaptor StorageDevice) report, used by tests/storage.c.
 */
#include <cstring>
#include "brookesia/hal_interface.hpp"
#include "brookesia/hal_interface/interfaces/storage/file_system.hpp"
#include "bm_test.h"

using esp_brookesia::hal::storage::FileSystemIface;

namespace {

esp_brookesia::hal::InterfaceHandle<FileSystemIface> s_fs;

const char *fs_type_name(FileSystemIface::FileSystemType type)
{
    switch (type) {
    case FileSystemIface::FileSystemType::SPIFFS:
        return "SPIFFS";
    case FileSystemIface::FileSystemType::FATFS:
        return "FATFS";
    case FileSystemIface::FileSystemType::LittleFS:
        return "LittleFS";
    }
    return "?";
}

} // namespace

// Acquire FileSystemIface (initializes the adaptor StorageDevice, hence `fs_sdcard`) and print its entries.
// Returns true when an SD card entry is listed at `mount_point`; `*capacity_ok` tells whether its capacity
// could be read (only when mounted).
extern "C" bool bm_test_storage_iface_report(const char *mount_point, bool *capacity_ok)
{
    *capacity_ok = false;
    if (!s_fs) {
        s_fs = esp_brookesia::hal::acquire_first_interface<FileSystemIface>();
    }
    if (!s_fs) {
        bm_test_log("sd: no FileSystemIface (CONFIG_BROOKESIA_HAL_ADAPTOR_STORAGE_* off, or StorageDevice failed)");
        return false;
    }
    bool found = false;
    for (const auto &info : s_fs->get_all_info()) {
        const bool sd = info.medium_type == FileSystemIface::MediumType::SDCard;
        FileSystemIface::Capacity capacity;
        const bool cap = s_fs->get_capacity(info.mount_point, capacity);
        bm_test_log("sd: iface %s %s at %s: %s", fs_type_name(info.fs_type), sd ? "SDCard" : "Flash",
                    info.mount_point != nullptr ? info.mount_point : "?",
                    cap ? "" : "capacity unavailable (not mounted)");
        if (cap) {
            bm_test_log("sd: iface capacity total %llu MB, used %llu MB, free %llu MB",
                        static_cast<unsigned long long>(capacity.total_bytes >> 20),
                        static_cast<unsigned long long>(capacity.used_bytes >> 20),
                        static_cast<unsigned long long>(capacity.free_bytes >> 20));
        }
        if (sd && (info.mount_point != nullptr) && (mount_point != nullptr) &&
                (std::strcmp(info.mount_point, mount_point) == 0)) {
            found = true;
            *capacity_ok = cap;
        }
    }
    return found;
}
