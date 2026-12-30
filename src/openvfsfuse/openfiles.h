// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Nextcloud GmbH and Nextcloud contributors

#pragma once

#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <sys/types.h>
#include <utility>

/**
 * Counts the open descriptors of each file.
 *
 * Files are identified by their inode, so renaming an open file does not matter.
 */
class OpenFiles
{
    using Inode = std::pair<dev_t, ino_t>;

public:
    /// Counts the file at a path as open for as long as the hold exists.
    class Hold
    {
    public:
        Hold(OpenFiles &openFiles, const std::filesystem::path &path);
        ~Hold();

        Hold(const Hold &) = delete;
        Hold &operator=(const Hold &) = delete;

    private:
        OpenFiles &_openFiles;
        Inode _inode;
    };

    void add(int fd);
    void remove(int fd);

    /**
     * Run @p action unless the file at @p path is open. The file cannot be
     * opened while @p action runs: add() and Hold wait for it to finish.
     *
     * Returns the result of @p action, or false if the file is open.
     */
    bool runIfClosed(const std::filesystem::path &path, const std::function<bool()> &action);

private:
    static Inode inodeOf(int fd);
    static Inode inodeOf(const std::filesystem::path &path);

    void add(const Inode &inode);
    void remove(const Inode &inode);

    std::mutex _mutex;
    std::map<Inode, int> _descriptors;
};
