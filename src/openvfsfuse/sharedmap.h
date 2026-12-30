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

#ifndef SHAREDMAP_H
#define SHAREDMAP_H

#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <string>

/**
 * The states a hydration job can be in. A job starts out Running and is moved to
 * one of the other states by the socket thread.
 */
enum class HydJobState { Success = 0, Running = 1, Failed = -1, Refused = -2 };

/**
 * The HydJob class represents a hydration job that is stored in the job queue
 * and passes data between fuse- and worker thread
 */
class HydJob
{
public:
    HydJobState _state;
    int _refs = 0; ///< number of openers waiting on this job
    std::string _path; ///< file the job hydrates, used to coalesce concurrent openers

    std::string stateStr() const
    {
        switch (_state) {
        case HydJobState::Success:
            return "success";
        case HydJobState::Failed:
            return "failed";
        case HydJobState::Running:
            return "running";
        case HydJobState::Refused:
            return "refused";
        default:
            return "undef";
        }
    }
};

/**
 * Outcome of a hydration job after it left the Running state.
 */
enum class HydJobResult {
    Succeeded, ///< the client reported the file as hydrated
    Failed, ///< the client reported an error, or the request could not be sent
    Refused, ///< the client does not permit to dehydrate the file
    TimedOut, ///< the client did not answer within the timeout
    Lost, ///< the job vanished from the map, which should not happen
};


class SharedMap
{
public:
    SharedMap();
    void insert(int key, const HydJob &value);

    bool get(int key, HydJob &outValue);
    bool remove(int id);

    /**
     * Attach the caller to the running hydration job for @p path, or register
     * @p newId as the job for it. Concurrent openers of one file thereby share a
     * single request. Returns the id to wait on; @p created tells whether it is
     * @p newId, ie. whether the caller has to send the request.
     * Every successful call must be paired with release().
     */
    int joinOrCreate(const std::string &path, int newId, bool &created);

    /// Follow a rename of @p from to @p to (a file or a directory) in the paths of the running jobs.
    void renamePath(const std::string &from, const std::string &to);

    /// Drop one reference; the job is erased once the last waiter is gone.
    void release(int key);

    bool setState(int key, const HydJobState &state);

    /**
     * Block until the job identified by @p key leaves the Running state, or
     * until @p timeout has elapsed.
     *
     * The wait is bounded by wall-clock time rather than by a number of polls,
     * and a state change is observed as soon as the socket thread publishes it.
     */
    HydJobResult waitForJob(int key, std::chrono::milliseconds timeout);

    /// Let all current and future waits fail at once, so that nothing waits for
    /// the client during shutdown.
    void cancelAll();

    void printAll();
    void setDesktopClientPid(long pid);
    long desktopClientPid();

private:
    std::map<int, HydJob> _data;
    std::mutex _mutex;
    std::condition_variable _cv;
    long _pid;
    bool _cancelled = false;
};


#endif // SHAREDMAP_H
