// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2023 Klaas Freitag <kfreitag@owncloud.com>
// SPDX-FileCopyrightText: 2025  Klaas Freitag <k.freitag@opencloud.eu>

/*
 * This work is based on the nice work of Rémi Flament - remipouak at gmail.com
 * called loggedFS: https://github.com/rflament/loggedfs
 */

#ifdef linux
/* For pread()/pwrite() */
#define _X_SOURCE 500
#endif

#include "openvfsfuse.h"

#include "dehydrator.h"
#include "openfiles.h"
#include "openvfs/openvfs.h"
#include "openvfs/xattr.h"
#include "sharedmap.h"
#include "socketthread.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <dirent.h>
#include <errno.h>
#include <format>
#include <fuse3/fuse.h>
#include <grp.h>
#include <iostream>
#include <pwd.h>
#include <stdarg.h>
#include <stdio.h>
#include <unistd.h>

#include <nlohmann/json.hpp>

#ifdef __APPLE__
#include <libproc.h>
#else
#include <syslog.h>
#endif

using json = nlohmann::json;

namespace {

class VFSFuseContext
{
public:
    VFSFuseContext(openVFSfuse_Args args)
        : _mountPoint(args.mountPoint)
        , _owner(args.owner)
        , _rootHandle(open(_mountPoint.c_str(), 0))
        , _appsNoHydrateFull(args.appsNoHydrateFull)
        , _appsNoHydrateEndsWith(args.appsNoHydrateEndsWith)
        , _hydrationTimeout(args.hydrationTimeout)
        , _autoDehydrationEnabled(args.autoDehydration.enabled)
        , _debugEnabled(args.debugEnabled)
    {
        assert(!_instance);

        _instance = this;
    }

    ~VFSFuseContext() { close(_rootHandle); }

    /***
     * We are an overlay file system, using the same path internally and externally.
     * To trick fuse and prevent it from intercepting our calls to the underlying file system,
     * we chdir to the root and use relative paths internally.
     */
    std::filesystem::path getInternalPath(const std::filesystem::path &path)
    {
        if (fchdir(_rootHandle) == -1) {
            std::cerr << "Failed to chdir to root: " << strerror(errno) << std::endl;
            abort();
        }
        return "." + path.native();
    }

    std::filesystem::path getExternalPath(const std::filesystem::path &path)
    {
        // ./foo
        if (path.is_relative()) {
            return _mountPoint / path;
        } else {
            // original_path /foo
            return _mountPoint.native() + path.native();
        }
    }

    auto mountPoint() const { return _mountPoint; }

    auto owner() const { return _owner; }

    static auto &instance() { return *_instance; }

    bool blockedToOpen(const std::string &app)
    {
        return std::ranges::find(_appsNoHydrateFull, app) != _appsNoHydrateFull.cend()
            || std::ranges::find_if(_appsNoHydrateEndsWith, [app](const auto &a) { return app.ends_with(a); }) != _appsNoHydrateEndsWith.cend();
    }

    bool debugEnabled() const { return _debugEnabled; }

    /// How long open() waits for the desktop client to hydrate a file.
    auto hydrationTimeout() const { return _hydrationTimeout; }

    bool autoDehydrationEnabled() const { return _autoDehydrationEnabled; }

private:
    static VFSFuseContext *_instance;
    std::filesystem::path _mountPoint;
    std::string _owner;
    int _rootHandle;
    std::vector<std::string> _appsNoHydrateFull;
    std::vector<std::string> _appsNoHydrateEndsWith;
    std::chrono::milliseconds _hydrationTimeout;
    bool _autoDehydrationEnabled;
    bool _debugEnabled;
};

VFSFuseContext *VFSFuseContext::_instance = nullptr;

auto getInternalPath(const std::string &path)
{
    return VFSFuseContext::instance().getInternalPath(path);
}

// FUSE reports the *thread* id of the caller in fuse_context::pid, while the
// desktop client announces its process id over the socket API. A client that
// writes the content it downloaded from a worker thread therefore fails the
// identity check in openVFSfuse_open(), and its own write is treated as a
// foreign access that needs hydrating -- which deadlocks the very hydration it
// is answering.
//
// A thread of the client is visible as /proc/<pid>/task/<tid>, so one stat()
// answers the question without reading or parsing anything. On platforms
// without /proc only the direct comparison applies, which is what was there
// before.
bool callerBelongsToProcess(pid_t callerThreadId, long processId)
{
    if (callerThreadId <= 0 || processId <= 0) {
        return false;
    }
    if (callerThreadId == processId) {
        return true;
    }
#ifdef __APPLE__
    return false;
#else
    std::error_code ignored;
    return std::filesystem::exists(std::format("/proc/{}/task/{}", processId, callerThreadId), ignored);
#endif
}

/*
 * Returns the name of the process which accessed the file system.
 */
std::string getcallername(fuse_context *context)
{
    if (context->pid == 0) {
        return "pid: 0";
    }
#ifdef __APPLE__
    std::string out(PROC_PIDPATHINFO_MAXSIZE, 0);
    const auto size = proc_pidpath(context->pid, out.data(), out.size());
    if (size > 0) {
        out.resize(size);
        return out;
    }
    std::cerr << "Failed to locate process name for: " << context->pid << " error: " << strerror(errno) << std::endl;
    return "unknown: pid: " + std::to_string(context->pid);
#else
    try {
        return std::filesystem::read_symlink(std::filesystem::path(std::format("/proc/{}/exe", context->pid)));
    } catch (std::filesystem::filesystem_error const &ex) {
        std::cerr << "Failed to locate process name for: " << context->pid << " error: " << ex.what() << std::endl;
        return "unknown: pid: " + std::to_string(context->pid);
    }
#endif
}

}

static SharedMap _jobs;
static OpenFiles _openFiles;
static SocketThread _socketThread("SocketThread", _jobs);

// FUSE dispatches requests from several threads, so the transfer id needs to be atomic
static std::atomic<int> _transfer_id{12};


void openvfsfuse_log(const std::string &path, const char *action, int returncode, const char *format, ...)
{
    if (!VFSFuseContext::instance().debugEnabled()) {
        return;
    }
    // FIXME - whitelist of pathes that are not logged at all?
    if (path == "./.OpenCloudSync.log")
        return;

    va_list args;
    char *buf = nullptr;
    va_start(args, format);
    vasprintf(&buf, format, args);
    va_end(args);

    auto context = fuse_get_context();
    const auto successCode = returncode >= 0 ? "✅" : "❌";
    const auto message = context
        ? std::format("[ pid = {} {} uuid = {}] {} {} {} {}", context->pid, getcallername(context), context->uid, action, buf, path, successCode)
        : std::format("[ openvfsfuse ] {} {} {} {}", action, buf, path, successCode);
    std::cout << message << std::endl;
#ifndef __APPLE__
    syslog(LOG_INFO, "%s", message.c_str());
#endif
    free(buf);
}

static void *openVFSfuse_init(struct fuse_conn_info *, fuse_config *cfg)
{
    openvfsfuse_log("/path", "_init", 1, "**** INIT called");

    // use the system inodes instead of the libfuse generated
    cfg->use_ino = 1;
    cfg->attr_timeout = 0;
    cfg->entry_timeout = 0;
    cfg->negative_timeout = 0;

    // libfuse changes the working directory while it starts, but the internal
    // paths are relative to the sync root.
    getInternalPath("");
    auto *autoDehydration = static_cast<AutoDehydration *>(fuse_get_context()->private_data);
    autoDehydration->start();
    return autoDehydration;
}


static int openVFSfuse_getattr(const char *orig_path, struct stat *stbuf, fuse_file_info *)
{
    const auto path = getInternalPath(orig_path);
    const auto res = lstat(path.c_str(), stbuf);
    openvfsfuse_log(path, "getattr", res, "getattr inode: %ld", stbuf->st_ino);

    if (res == -1) {
        return -errno;
    }

    // read the virtual size if it is not a dir and has a dehydrated attribute
    if (!S_ISDIR(stbuf->st_mode)) {
        if (const auto attr = OpenVFS::PlaceHolderAttributes::fromAttributes(path)) {
            if (attr->state == OpenVFS::Constants::States::DeHydrated) {
                stbuf->st_size = static_cast<decltype(stbuf->st_size)>(attr->size);
            }
        }
    }
    return 0;
}

static int openVFSfuse_access(const char *orig_path, int mask)
{
    const auto path = getInternalPath(orig_path);
    const int res = access(path.c_str(), mask);
    openvfsfuse_log(path, "access", res, "");
    if (res == -1)
        return -errno;

    return 0;
}

static int openVFSfuse_readlink(const char *orig_path, char *buf, size_t size)
{
    const auto path = getInternalPath(orig_path);
    const auto res = readlink(path.c_str(), buf, size - 1);
    openvfsfuse_log(path, "readlink", res, "readlink");

    if (res == -1)
        return -errno;

    buf[res] = '\0';

    return 0;
}

static int openVFSfuse_readdir(const char *orig_path, void *buf, fuse_fill_dir_t filler, off_t offset, fuse_file_info *fi, fuse_readdir_flags)
{
    DIR *dp;
    struct dirent *de;
    int res;

    (void)offset;
    (void)fi;

    const auto path = getInternalPath(orig_path);

    dp = opendir(path.c_str());
    if (dp == nullptr) {
        res = -errno;
        openvfsfuse_log(path, "readdir", -1, "");

        return res;
    }

    struct stat st = {};
    while ((de = readdir(dp)) != nullptr) {
        st.st_ino = de->d_ino;
        st.st_mode = de->d_type << 12;
        if (filler(buf, de->d_name, &st, 0, static_cast<fuse_fill_dir_flags>(0))) {
            break;
        }
    }

    closedir(dp);
    openvfsfuse_log(path, "readdir", 0, "");


    return 0;
}

static int openVFSfuse_mknod(const char *orig_path, mode_t mode, dev_t rdev)
{
    int res;
    const auto path = getInternalPath(orig_path);

    if (S_ISREG(mode)) {
        res = open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY, mode);
        openvfsfuse_log(path, "mknod", res, "mknod %o S_IFREG (normal file creation)", mode);
        if (res >= 0)
            res = close(res);
    } else if (S_ISFIFO(mode)) {
        res = mkfifo(path.c_str(), mode);
        openvfsfuse_log(path, "mkfifo", res, "mkfifo %o S_IFFIFO (fifo creation)", mode);
    } else {
        res = mknod(path.c_str(), mode, rdev);
        if (S_ISCHR(mode)) {
            openvfsfuse_log(path, "mknod", res, "mknod %o (character device creation)", mode);
        }
        /*else if (S_IFBLK(mode))
        {
        openvfsfuse_log(path,"mknod",res,"mknod %o (block device creation)", mode);
        }*/
        else
            openvfsfuse_log(path, "mknod", res, "mknod %o", mode);
    }


    if (res == -1) {
        return -errno;
    } else {
        lchown(path.c_str(), fuse_get_context()->uid, fuse_get_context()->gid);
    }


    return 0;
}

static int openVFSfuse_mkdir(const char *orig_path, mode_t mode)
{
    int res;
    const auto path = getInternalPath(orig_path);
    res = mkdir(path.c_str(), mode);
    openvfsfuse_log(path, "mkdir", res, "mkdir mode %o", mode);

    if (res == -1) {
        return -errno;
    } else
        lchown(path.c_str(), fuse_get_context()->uid, fuse_get_context()->gid);

    return 0;
}

static int openVFSfuse_unlink(const char *orig_path)
{
    int res;
    const auto path = getInternalPath(orig_path);
    res = unlink(path.c_str());
    openvfsfuse_log(path, "unlink", res, "");

    if (res == -1)
        return -errno;

    return 0;
}

static int openVFSfuse_rmdir(const char *orig_path)
{
    int res;
    const auto path = getInternalPath(orig_path);
    res = rmdir(path.c_str());
    openvfsfuse_log(path, "rmdir", res, "");

    if (res == -1)
        return -errno;
    return 0;
}

static int openVFSfuse_symlink(const char *from, const char *orig_to)
{
    int res;

    const auto to = getInternalPath(orig_to);

    res = symlink(from, to.c_str());

    openvfsfuse_log(to, "symlink", res, "symlink from %s to %s", from, to.c_str());

    if (res == -1) {
        return -errno;
    } else {
        lchown(to.c_str(), fuse_get_context()->uid, fuse_get_context()->gid);
    }

    return 0;
}

static int openVFSfuse_rename(const char *orig_from, const char *orig_to, unsigned int flags)
{
    (void)flags;
    int res;
    const auto from = getInternalPath(orig_from);
    const auto to = getInternalPath(orig_to);
    res = rename(from.c_str(), to.c_str());
    openvfsfuse_log(from, "rename", res, "rename %s to %s", from.c_str(), to.c_str());

    if (res == -1) {
        return -errno;
    }
    _jobs.renamePath(from, to);
    return 0;
}

static int openVFSfuse_link(const char *orig_from, const char *orig_to)
{
    int res;

    const auto from = getInternalPath(orig_from);
    const auto to = getInternalPath(orig_to);

    res = link(from.c_str(), to.c_str());
    openvfsfuse_log(to, "link", res, "hard link from %s to %s", from.c_str(), to.c_str());

    if (res == -1) {
        return -errno;
    } else {
        lchown(to.c_str(), fuse_get_context()->uid, fuse_get_context()->gid);
    }

    return 0;
}

static int openVFSfuse_chmod(const char *orig_path, mode_t mode, fuse_file_info *)
{
    int res;
    const auto path = getInternalPath(orig_path);
    res = chmod(path.c_str(), mode);
    openvfsfuse_log(path, "chmod", res, "chmod to %o", mode);

    if (res == -1) {
        return -errno;
    }

    return 0;
}

static char *getusername(uid_t uid)
{
    struct passwd *p = getpwuid(uid);
    if (p != nullptr)
        return p->pw_name;
    return nullptr;
}

static char *getgroupname(gid_t gid)
{
    struct group *g = getgrgid(gid);
    if (g != nullptr)
        return g->gr_name;
    return nullptr;
}

static int openVFSfuse_chown(const char *orig_path, uid_t uid, gid_t gid, fuse_file_info *)
{
    int res;
    const auto path = getInternalPath(orig_path);
    res = lchown(path.c_str(), uid, gid) == -1 ? -errno : 0;

    char *username = getusername(uid);
    char *groupname = getgroupname(gid);

    if (username != nullptr && groupname != nullptr)
        openvfsfuse_log(path, "chown", res, "chown to %d:%d %s:%s", uid, gid, username, groupname);
    else
        openvfsfuse_log(path, "chown", res, "chown to %d:%d", uid, gid);

    return res;
}

static int openVFSfuse_truncate(const char *orig_path, off_t size, fuse_file_info *fi)
{
    int res;

    const auto path = getInternalPath(orig_path);
    // fi is set when the truncation goes through an open descriptor and null
    // for a path-based truncate(). Truncating through a descriptor must not be
    // re-checked against the file's mode, so use it when it is there.
    res = fi ? ftruncate(fi->fh, size) : truncate(path.c_str(), size);
    if (res == -1) {
        const auto error = errno;
        openvfsfuse_log(path, "truncate", -1, "truncate to %jd bytes", static_cast<std::intmax_t>(size));
        return -error;
    }
    openvfsfuse_log(path, "truncate", 0, "truncate to %jd bytes", static_cast<std::intmax_t>(size));

    return 0;
}

static int openVFSfuse_utimens(const char *orig_path, const struct timespec ts[2], fuse_file_info *)
{
    int res;
    const auto path = getInternalPath(orig_path);

    res = utimensat(AT_FDCWD, path.c_str(), ts, AT_SYMLINK_NOFOLLOW);

    openvfsfuse_log(path, "utimens", res, "");

    if (res == -1) {
        return -errno;
    }

    return 0;
}

static int openVFSfuse_create(const char *orig_path, mode_t mode, struct fuse_file_info *fi)
{
    const auto path = getInternalPath(orig_path);

    const int res = open(path.c_str(), fi->flags, mode);
    if (res == -1) {
        openvfsfuse_log(path, "create", -1, "create %o", static_cast<unsigned int>(mode));
        return -errno;
    }

    if (fchown(res, fuse_get_context()->uid, fuse_get_context()->gid) == -1) {
        const auto cleanupError = unlink(path.c_str()) == -1 ? errno : 0;
        close(res);
        openvfsfuse_log(path, "create", -1, "set ownership after create %o", static_cast<unsigned int>(mode));
        if (cleanupError != 0) {
            openvfsfuse_log(path, "create", -1, "failed to remove incomplete file: errno %d", cleanupError);
        }
        return -errno;
    }
    openvfsfuse_log(path, "create", 0, "create %o", static_cast<unsigned int>(mode));
    _openFiles.add(res);
    fi->fh = res;

    return 0;
}

static int openVFSfuse_open(const char *orig_path, struct fuse_file_info *fi)
{
    int res{0};
    const auto path = getInternalPath(orig_path);

    const auto opener = getcallername(fuse_get_context());

    // Count the file as open before its state is checked below, so that it
    // cannot be dehydrated before the descriptor exists.
    const OpenFiles::Hold hold(_openFiles, path);

    openvfsfuse_log(path, "open", res, "%d %s by %s", fi->flags, path.c_str(), opener.c_str());

    // The desktop client must not be blocked from accessing the file
    // to be able to overwrite it.
    const bool isDesktopClient = callerBelongsToProcess(fuse_get_context()->pid, _jobs.desktopClientPid());
    if (isDesktopClient) {
        openvfsfuse_log(path, "open", res, "Desktop client tries to access, bypassing!");
    } else {
        const auto attribs = OpenVFS::PlaceHolderAttributes::fromAttributes(path);
        if (attribs && attribs->state != OpenVFS::Constants::States::Hydrated) {
            // The file is virtual or being hydrated. Readers must not see it
            // before hydration is complete, so they wait for it.

            // ignore list of apps that must not cause a hydration
            if (VFSFuseContext::instance().blockedToOpen(opener)) {
                openvfsfuse_log(path, "open", 0, "blocked hydration for not permitted app %s", opener.c_str());
                return -EPERM;
            }

            // Concurrent openers of the same file share one hydration job. A
            // job is registered *before* the request is handed over: PostMsg()
            // only queues, so the answer may arrive before this thread runs
            // again, and a waiter must never miss a job it just posted.
            bool created{false};
            const int jobId = _jobs.joinOrCreate(path, ++_transfer_id, created);

            if (created) {
                std::shared_ptr<MsgData> msgData(new MsgData());
                msgData->msg = "V2/HYDRATE_FILE";
                msgData->file = VFSFuseContext::instance().getExternalPath(attribs->absolutePath);
                msgData->fileId = attribs->fileId;
                msgData->requester = opener;
                msgData->id = jobId;

                openvfsfuse_log(path, "open", 0, "Requesting hydration %s: %d", path.c_str(), jobId);

                if (!_socketThread.PostMsg(msgData)) {
                    _jobs.release(jobId);
                    openvfsfuse_log(path, "open", 0, "Could not queue hydration request %d, shutting down", jobId);
                    return -EIO;
                }
            } else {
                openvfsfuse_log(path, "open", 0, "Joining running hydration job %d", jobId);
            }

            // Block until the client answers or the timeout expires.
            const auto result = _jobs.waitForJob(jobId, VFSFuseContext::instance().hydrationTimeout());
            _jobs.release(jobId);

            switch (result) {
            case HydJobResult::Succeeded:
                // The client's reply is authoritative. The placeholder is replaced by the
                // client, so neither its inode nor its xattrs are reliable at this point.
                openvfsfuse_log(path, "open", 0, "Successfully finished job %d", jobId);
                break;
            case HydJobResult::Failed:
            case HydJobResult::Refused:
                openvfsfuse_log(path, "open", 0, "Failed job %d", jobId);
                return -EIO;
            case HydJobResult::TimedOut:
                openvfsfuse_log(path, "open", 0, "TIMEOUT - no answer from client for job %d", jobId);
                return -ETIMEDOUT;
            case HydJobResult::Lost:
                openvfsfuse_log(path, "open", 0, "Job queue does not have job %d", jobId);
                return -EIO;
            }
        }
    }
    // File is not dehydrated and it is just going to be opened
    res = open(path.c_str(), fi->flags);

    if (res == -1) {
        return -errno;
    }

    if (VFSFuseContext::instance().autoDehydrationEnabled() && !isDesktopClient) {
        // The access time tells when the file was last used, but depending on
        // the mount options the file system does not keep it up to date.
        const timespec times[2] = {{.tv_sec = 0, .tv_nsec = UTIME_NOW}, {.tv_sec = 0, .tv_nsec = UTIME_OMIT}};
        futimens(res, times);
    }

    _openFiles.add(res);
    fi->fh = res;
    return 0;
}

static int openVFSfuse_read(const char *orig_path, char *buf, size_t size, off_t offset, struct fuse_file_info *fi)
{
    int res;
    const auto path = getInternalPath(orig_path);

    openvfsfuse_log(path, "read", 0, "read %d bytes at offset %d", size, offset);
    res = pread(fi->fh, buf, size, offset);
    if (res == -1) {
        res = -errno;
        openvfsfuse_log(path, "read", -1, "read %d bytes at offset %d", size, offset);
    } else {
        openvfsfuse_log(path, "read", 0, "%d bytes read at offset %d", res, offset);
    }

    return res;
}

static int openVFSfuse_write(const char *orig_path, const char *buf, size_t size, off_t offset, struct fuse_file_info *fi)
{
    int res;
    const auto path = getInternalPath(orig_path);

    openvfsfuse_log(path, "write", 0, "write %zu bytes at offset %jd", size, static_cast<std::intmax_t>(offset));
    res = pwrite(fi->fh, buf, size, offset);
    if (res == -1) {
        res = -errno;
        openvfsfuse_log(path, "write", -1, "write %zu bytes at offset %jd", size, static_cast<std::intmax_t>(offset));
    } else {
        openvfsfuse_log(path, "write", 0, "%d bytes written at offset %jd", res, static_cast<std::intmax_t>(offset));
    }

    return res;
}

static int openVFSfuse_statfs(const char *orig_path, struct statvfs *stbuf)
{
    int res;
    const auto path = getInternalPath(orig_path);
    res = statvfs(path.c_str(), stbuf);
    openvfsfuse_log(path, "statfs", res, "");

    if (res == -1)
        return -errno;

    return 0;
}

static int openVFSfuse_release(const char *orig_path, struct fuse_file_info *fi)
{
    (void)orig_path;
    const auto path = getInternalPath(orig_path);

    openvfsfuse_log(path, "close", 0, "");

    _openFiles.remove(static_cast<int>(fi->fh));
    close(fi->fh);
    return 0;
}

static int openVFSfuse_fsync(const char *orig_path, int isdatasync, struct fuse_file_info *fi)
{
    const auto path = getInternalPath(orig_path);

    (void)orig_path;
    (void)isdatasync;
    (void)fi;
    openvfsfuse_log(path, "fsync", 0, "");

    // TODO:: immplement
    return 0;
}

/* xattr operations are optional and can safely be left unimplemented */
static int openVFSfuse_setxattr(const char *orig_path, const char *name, const char *value, size_t size, int flags)
{
    const auto path = getInternalPath(orig_path);
    return Xattr::setxattr(path, name, value, size, flags);
}

static int openVFSfuse_getxattr(const char *orig_path, const char *name, char *value, size_t size)
{
    /**
     * if size is zero, getxattr returns the required size of the buffer.
     * See https://linux.die.net/man/2/getxattr
     */
    const auto copyDataResult = [&](const auto &s) -> int {
        if (size == 0) {
            return static_cast<int>(s.size());
        } else if (s.size() <= size) {
            std::ranges::copy(s, value);
            return static_cast<int>(s.size());
        }
        return -ERANGE;
    };
    const auto path = getInternalPath(orig_path);
    if (name == OpenVFS::Constants::XAttributeNames::RealSize) {
        struct stat statbuf = {};
        if (lstat(path.c_str(), &statbuf) == -1) {
            return -errno;
        }
        return copyDataResult(std::to_string(statbuf.st_size));
    }
    const auto ret = Xattr::getxattr(path, name, value, size);
    if (ret == -ENODATA && name == OpenVFS::Constants::XAttributeNames::Data) {
        errno = 0;
        // return the default value for the attributes
        static const auto defaultData = [] {
            auto attributes = OpenVFS::PlaceHolderAttributes::create({}, {}, {}, {});
            attributes.state = OpenVFS::Constants::States::Hydrated;
            return attributes.toData();
        }();
        openvfsfuse_log(path, "getxattr", 0, "Returning default data for %s", name);
        return copyDataResult(defaultData);
    }
    return ret;
}

static int openVFSfuse_listxattr(const char *orig_path, char *list, size_t size)
{
    const auto path = getInternalPath(orig_path);
    return Xattr::listxattr(path, list, size);
}

static int openVFSfuse_removexattr(const char *orig_path, const char *name)
{
    const auto path = getInternalPath(orig_path);
    return Xattr::removexattr(path, name);
}

int initializeOpenVFSFuse(openVFSfuse_Args &openVFSArgs)
{
    const auto contextInstance = std::make_unique<VFSFuseContext>(openVFSArgs);

    // First, check if the mount point has a xattr that shows that it's ours
    if (const auto info = OpenVFS::Registration::fromAttributes(contextInstance->mountPoint())) {
        if (info.owner() != contextInstance->owner()) {
            std::cerr << "Mount point " << contextInstance->mountPoint() << " is not owned by " << contextInstance->owner() << std::endl;
            return -1;
        }
    } else {
        std::cerr << "No registration info found for mount point " << contextInstance->mountPoint() << " " << info.error() << std::endl;
        return -1;
    }

    umask(0);
    fuse_operations openVFSfuse_oper = {};
    openVFSfuse_oper.init = openVFSfuse_init;
    openVFSfuse_oper.getattr = openVFSfuse_getattr;
    openVFSfuse_oper.access = openVFSfuse_access;
    openVFSfuse_oper.readlink = openVFSfuse_readlink;
    openVFSfuse_oper.readdir = openVFSfuse_readdir;
    openVFSfuse_oper.mknod = openVFSfuse_mknod;
    openVFSfuse_oper.mkdir = openVFSfuse_mkdir;
    openVFSfuse_oper.symlink = openVFSfuse_symlink;
    openVFSfuse_oper.unlink = openVFSfuse_unlink;
    openVFSfuse_oper.rmdir = openVFSfuse_rmdir;
    openVFSfuse_oper.rename = openVFSfuse_rename;
    openVFSfuse_oper.link = openVFSfuse_link;
    openVFSfuse_oper.chmod = openVFSfuse_chmod;
    openVFSfuse_oper.chown = openVFSfuse_chown;
    openVFSfuse_oper.truncate = openVFSfuse_truncate;
    openVFSfuse_oper.utimens = openVFSfuse_utimens;
    openVFSfuse_oper.open = openVFSfuse_open;
    openVFSfuse_oper.create = openVFSfuse_create;
    openVFSfuse_oper.read = openVFSfuse_read;
    openVFSfuse_oper.write = openVFSfuse_write;
    openVFSfuse_oper.statfs = openVFSfuse_statfs;
    openVFSfuse_oper.release = openVFSfuse_release;
    openVFSfuse_oper.fsync = openVFSfuse_fsync;
    openVFSfuse_oper.setxattr = openVFSfuse_setxattr;
    openVFSfuse_oper.getxattr = openVFSfuse_getxattr;
    openVFSfuse_oper.listxattr = openVFSfuse_listxattr;
    openVFSfuse_oper.removexattr = openVFSfuse_removexattr;

    assert(!openVFSArgs.socketPath.empty());
    if (!_socketThread.CreateThread(openVFSArgs.socketPath)) {
        std::cerr << "Unable to create the socket thread" << std::endl;
        return -1;
    }

    std::cout << "openVFSfuse starting: PID:" << getpid();
    std::cout << ", Socket:" << openVFSArgs.socketPath << std::endl;
    std::cout << "fuse command: ";

    std::vector<const char *> fuseArgsArray;
    for (const auto &s : openVFSArgs.fuseArgv) {
        fuseArgsArray.push_back(s.data());
        std::cout << s << " ";
    }
    fuseArgsArray.push_back(nullptr);
    std::cout << std::endl;
#if FUSE_VERSION > FUSE_MAKE_VERSION(3, 2)
    fuse_set_log_func([](fuse_log_level level, const char *fmt, va_list ap) {
        (void)level;
        auto *context = fuse_get_context();
        char *buf = nullptr;
        vasprintf(&buf, fmt, ap);
        const auto message = std::format("fuse: {} {}", context ? getcallername(context) : "", buf);
        std::cout << message;
#ifndef __APPLE__
        syslog(LOG_INFO, "%s", message.c_str());
#endif
        free(buf);
    });
#endif
    const auto root = getInternalPath("");
    Dehydrator dehydrator(root, contextInstance->mountPoint(), _openFiles, _jobs, _socketThread, _transfer_id);
    AutoDehydration autoDehydration(openVFSArgs.autoDehydration, root, dehydrator);
    const auto out = fuse_main(openVFSArgs.fuseArgv.size(), const_cast<char **>(fuseArgsArray.data()), &openVFSfuse_oper, &autoDehydration);
    _jobs.cancelAll();

    std::cout << "openVFSfuse closing." << std::endl;
    return out;
}
