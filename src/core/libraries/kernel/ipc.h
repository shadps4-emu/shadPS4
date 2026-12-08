// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <filesystem>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include "common/types.h"

namespace Libraries {
struct HleModuleDefinition;
}

namespace Libraries::Kernel {

template <typename T>
class NamedKernelRegistry {
public:
    explicit NamedKernelRegistry(u64 first_handle = 1) : m_next_handle{first_handle} {}

    u64 Create(const std::string& name, bool openable, const std::shared_ptr<T>& obj,
               s32 owner_pid = 0) {
        std::unique_lock lk{m_mutex};
        const u64 handle = AllocHandleLocked();
        m_handles.emplace(handle, HandleEntry{obj, owner_pid});
        if (openable) {
            m_named.insert_or_assign(name, obj);
        }
        return handle;
    }

    u64 Open(const std::string& name, s32 owner_pid = 0) {
        std::unique_lock lk{m_mutex};
        const auto it = m_named.find(name);
        if (it == m_named.end()) {
            return 0;
        }
        const u64 handle = AllocHandleLocked();
        m_handles.emplace(handle, HandleEntry{it->second, owner_pid});
        return handle;
    }

    std::shared_ptr<T> Get(u64 handle) const {
        if (handle == 0) {
            return nullptr;
        }
        std::shared_lock lk{m_mutex};
        const auto it = m_handles.find(handle);
        return it == m_handles.end() ? nullptr : it->second.obj;
    }

    bool Close(u64 handle) {
        if (handle == 0) {
            return false;
        }
        std::unique_lock lk{m_mutex};
        return m_handles.erase(handle) > 0;
    }

    std::shared_ptr<T> Delete(u64 handle) {
        if (handle == 0) {
            return nullptr;
        }
        std::unique_lock lk{m_mutex};
        const auto it = m_handles.find(handle);
        if (it == m_handles.end()) {
            return nullptr;
        }
        auto obj = std::move(it->second.obj);
        m_handles.erase(it);
        for (auto nit = m_named.begin(); nit != m_named.end();) {
            if (nit->second == obj) {
                nit = m_named.erase(nit);
            } else {
                ++nit;
            }
        }
        return obj;
    }

    template <typename Fn>
    void ForEachObject(Fn&& fn) const {
        std::vector<std::shared_ptr<T>> objs;
        {
            std::shared_lock lk{m_mutex};
            objs.reserve(m_handles.size());
            for (const auto& [handle, entry] : m_handles) {
                if (entry.obj) {
                    objs.push_back(entry.obj);
                }
            }
        }
        for (const auto& obj : objs) {
            fn(*obj);
        }
    }

    std::vector<std::shared_ptr<T>> EraseByPid(s32 pid) {
        std::vector<std::shared_ptr<T>> removed;
        if (pid == 0) {
            return removed;
        }
        std::unique_lock lk{m_mutex};
        for (auto it = m_handles.begin(); it != m_handles.end();) {
            if (it->second.owner_pid == pid) {
                removed.push_back(std::move(it->second.obj));
                it = m_handles.erase(it);
            } else {
                ++it;
            }
        }
        for (auto nit = m_named.begin(); nit != m_named.end();) {
            bool still_referenced = false;
            for (const auto& [handle, entry] : m_handles) {
                if (entry.obj == nit->second) {
                    still_referenced = true;
                    break;
                }
            }
            nit = still_referenced ? std::next(nit) : m_named.erase(nit);
        }
        return removed;
    }

private:
    struct HandleEntry {
        std::shared_ptr<T> obj;
        s32 owner_pid{0};
    };

    u64 AllocHandleLocked() {
        while (m_next_handle == 0 || m_handles.contains(m_next_handle)) {
            ++m_next_handle;
        }
        return m_next_handle++;
    }

    mutable std::shared_mutex m_mutex;
    u64 m_next_handle;
    std::unordered_map<u64, HandleEntry> m_handles;
    std::unordered_map<std::string, std::shared_ptr<T>> m_named;
};

void OnShmFileClosed(const std::filesystem::path& host_path);

std::array<u8, 16> GetPersistentOpenPsId();
std::array<u8, 16> GetPersistentDevKitIdPs(bool is_neo);

void RegisterIpc(HleModuleDefinition& module);

} // namespace Libraries::Kernel
