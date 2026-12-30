// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Nextcloud GmbH and Nextcloud contributors

#include "openfiles.h"

#include <sys/stat.h>

OpenFiles::Hold::Hold(OpenFiles &openFiles, const std::filesystem::path &path)
    : _openFiles(openFiles)
    , _inode(inodeOf(path))
{
    _openFiles.add(_inode);
}

OpenFiles::Hold::~Hold()
{
    _openFiles.remove(_inode);
}

void OpenFiles::add(int fd)
{
    add(inodeOf(fd));
}

void OpenFiles::remove(int fd)
{
    remove(inodeOf(fd));
}

bool OpenFiles::runIfClosed(const std::filesystem::path &path, const std::function<bool()> &action)
{
    const std::lock_guard lock(_mutex);
    return !_descriptors.contains(inodeOf(path)) && action();
}

OpenFiles::Inode OpenFiles::inodeOf(int fd)
{
    struct stat file = {};
    fstat(fd, &file);
    return {file.st_dev, file.st_ino};
}

OpenFiles::Inode OpenFiles::inodeOf(const std::filesystem::path &path)
{
    struct stat file = {};
    lstat(path.c_str(), &file);
    return {file.st_dev, file.st_ino};
}

void OpenFiles::add(const Inode &inode)
{
    const std::lock_guard lock(_mutex);
    ++_descriptors[inode];
}

void OpenFiles::remove(const Inode &inode)
{
    const std::lock_guard lock(_mutex);
    if (const auto it = _descriptors.find(inode); it != _descriptors.end() && --it->second == 0) {
        _descriptors.erase(it);
    }
}
