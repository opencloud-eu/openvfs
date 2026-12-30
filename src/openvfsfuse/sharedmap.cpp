// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2025 Klaas Freitag <k.freitag@opencloud.eu>

/*
 * openvfsfuse - a Fuse layer to handle virtual filesystem items of cloud storage
 * Copyright (C) 2025  Klaas Freitag <k.freitag@opencloud.eu>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */
#include <iostream>

#include "sharedmap.h"

SharedMap::SharedMap()
    : _pid(0)
{
}

void SharedMap::insert(int key, const HydJob &value)
{
    {
        std::lock_guard<std::mutex> lock(_mutex);
        _data[key] = value;
    }
    _cv.notify_all();
}

bool SharedMap::get(int key, HydJob &outValue)
{
    std::lock_guard<std::mutex> lock(_mutex);
    auto it = _data.find(key);
    if (it != _data.end()) {
        outValue = it->second;
        return true;
    }
    return false;
}

bool SharedMap::setState(int key, const HydJobState &state)
{
    std::lock_guard<std::mutex> lock(_mutex);

    auto it = _data.find(key);
    if (it == _data.end()) {
        return false;
    }
    it->second._state = state;
    _cv.notify_all();

    return true;
}

/*
 * Jobs are keyed by transfer id, so the job for a file is found by scanning for
 * its path. Only a few jobs are in flight at a time, which keeps the scan cheap.
 * Lookup and insertion happen under one lock, so two concurrent openers can never
 * both create a job for the same file.
 */
int SharedMap::joinOrCreate(const std::string &path, int newId, bool &created)
{
    std::lock_guard<std::mutex> lock(_mutex);
    for (auto &[id, job] : _data) {
        // a settled job may linger until its waiters left; it must not be reused
        if (job._path == path && job._state == HydJobState::Running) {
            ++job._refs;
            created = false;
            return id;
        }
    }
    _data[newId] = HydJob{._state = HydJobState::Running, ._refs = 1, ._path = path};
    created = true;
    return newId;
}

void SharedMap::renamePath(const std::string &from, const std::string &to)
{
    std::lock_guard<std::mutex> lock(_mutex);
    for (auto &[id, job] : _data) {
        if (job._path == from) {
            job._path = to;
        } else if (job._path.starts_with(from + "/")) {
            job._path = to + job._path.substr(from.size());
        }
    }
}

/*
 * Each opener holds one reference while it waits. The job is kept until the last
 * one is gone, so that late waiters still see the result instead of a lost job.
 */
void SharedMap::release(int key)
{
    {
        std::lock_guard<std::mutex> lock(_mutex);
        auto it = _data.find(key);
        if (it == _data.end()) {
            return;
        }
        if (--it->second._refs > 0) {
            return;
        }
        _data.erase(it);
    }
    _cv.notify_all();
}

HydJobResult SharedMap::waitForJob(int key, std::chrono::milliseconds timeout)
{
    std::unique_lock<std::mutex> lock(_mutex);

    const bool settled = _cv.wait_for(lock, timeout, [this, key] {
        const auto it = _data.find(key);
        return _cancelled || it == _data.end() || it->second._state != HydJobState::Running;
    });

    if (_cancelled) {
        return HydJobResult::Failed;
    }
    if (!settled) {
        return HydJobResult::TimedOut;
    }

    const auto it = _data.find(key);
    if (it == _data.end()) {
        return HydJobResult::Lost;
    }
    switch (it->second._state) {
    case HydJobState::Success:
        return HydJobResult::Succeeded;
    case HydJobState::Refused:
        return HydJobResult::Refused;
    default:
        return HydJobResult::Failed;
    }
}

void SharedMap::cancelAll()
{
    {
        std::lock_guard<std::mutex> lock(_mutex);
        _cancelled = true;
    }
    _cv.notify_all();
}

bool SharedMap::remove(int id)
{
    bool found{false};
    {
        std::lock_guard<std::mutex> lock(_mutex);
        auto it = _data.find(id);
        if (it != _data.end()) {
            _data.erase(it);
            found = true;
        }
    }
    if (found) {
        _cv.notify_all();
    }
    return found;
}

void SharedMap::setDesktopClientPid(long pid)
{
    std::lock_guard<std::mutex> lock(_mutex);
    _pid = pid;
}

long SharedMap::desktopClientPid()
{
    std::lock_guard<std::mutex> lock(_mutex);
    return _pid;
}

void SharedMap::printAll()
{
    std::lock_guard<std::mutex> lock(_mutex);
    for (auto &[k, v] : _data) {
        std::cout << k << ": " << v.stateStr() << "\n";
    }
}
