# OpenVFS Integration in the Desktop Client

OpenVFS is designed to be integrated into any desktop sync client so that users do not need to manage the FUSE layer manually. The client is responsible for mounting and unmounting the FUSE layer as sync connections are created or removed.

A sync client integrates openVFS by:

1. Linking `libopenvfs` (`OpenVFS::OpenVFS`) to register the sync root and read/write placeholder attributes.
2. Starting and stopping the `openvfs` FUSE daemon per sync root.
3. Implementing the client side of the socket API, so the daemon can request downloads.
4. Configuring apps that must not trigger downloads.

Requires Linux, FUSE 3 and a filesystem with `user.*` xattr support. No root needed.

## Registration

Before mounting, register the sync root:

```cpp
auto reg = OpenVFS::Registration::registerFilesystem(path, owner);
if (!reg) { /* reg.error() */ }
```

This sets the xattr `user.openvfs.registration`. `owner` must equal the `-o` value passed to the daemon.

* The daemon exits if the registration is missing or the owner differs.
* `registerFilesystem()` fails if another owner is registered.
* On removal: unmount first, then `Registration::unregisterFilesystem()`. Placeholders are not touched; hydrate or remove them yourself.

## Starting the FUSE Layer

The client mounts and unmounts the layer at the point of time sync connections are added or removed. Reference implementation: `startImpl()` in the
[OpenVFS plugin](https://github.com/opencloud-eu/desktop/blob/main/src/plugins/vfs/openvfs/vfs_openvfs.cpp) of the OpenCloud Desktop Client, called from the
[generic VFS code](https://github.com/opencloud-eu/desktop/blob/main/src/libsync/vfs/vfs.cpp).

The daemon can also be started individually for development or debugging:

```
openvfs [-d] [-f] [-p] -i <config> -o <owner> -s <socket> <absolute-sync-root>
```

| Option | Description |
|---|---|
| `-d` | Debug logging (implies foreground). Output goes to the client log. |
| `-f` | Run in the foreground. |
| `-p` | Public mount (`allow_other`, `default_permission`); needs `user_allow_other` in `/etc/fuse.conf`. |
| `-i <file>` | Config file (see below). |
| `-o <owner>` | Owner id, must match the registration xattr. |
| `-s <file>` | Socket of the desktop client. |
| `<dir>` | Absolute path of the sync root; it is mounted over itself. |

* The daemon mounts with `auto_unmount`. Unmount manually with `fusermount3 -u <dir>`.
* It connects to the socket once at startup and never reconnects. After a client restart, start a new daemon.
* Unmount on client shutdown and when a sync connection is removed.

## Configuration File

The configuration file is in JSON format. It can be passed to the daemon via `-i` command line option.

| Key | Description |
|---|---|
| `ignoreApps.byName` | Absolute executable paths that must not trigger hydration. |
| `ignoreApps.endsWith` | Suffixes of the caller's executable path, same purpose. |
| `hydrationTimeoutSeconds` | Max wait in `open()` for the client. Default `300`. |
| `autoDehydration` | Automatic dehydration of unused files, see below. |

A matching caller gets `EPERM` from `open()` of a dehydrated file. The shipped `config.json` is a starting point, not exhaustive: any indexer, thumbnailer or virus scanner not listed will download the whole sync root.

### Automatic Dehydration

If enabled, the daemon regularly frees up disk space by dehydrating files that were not opened for a while. They stay visible and are downloaded again when they are opened.

| Key in `autoDehydration` | Description |
|---|---|
| `enabled` | Default `false`. |
| `cadenceDays` | Days between two runs: `1`, `7` or `30`. With the default `0`, files are only dehydrated while disk space is low. |
| `dehydrationThresholdDays` | Days without an `open()` after which a file is unused, `0` to `365`. Default `30`. `0` never dehydrates. |
| `lowDiskSpacePercent` | Disk space is low while less than this percentage of it is available, `1` to `99`. Default `10`. Only used if `cadenceDays` is `0`. |

* The first check happens ten minutes after the mount.
* With a cadence, a run dehydrates all unused files. Without one, it starts with the file that was not opened for the longest time and stops once disk space is no longer low.
* Files that are pinned with `AlwaysLocal` or `Excluded`, directly or through a parent folder, are never dehydrated. The same goes for open files, hard links and files without write permission.
* The client has to support `V2/DEHYDRATE_FILE`, see below. Otherwise nothing is dehydrated.
* The time of the last run is stored in the xattr `user.openvfs.autodehydration` of the sync root.

## Placeholder Files

A placeholder is a 0-byte file with the extended file attribute `user.openvfs.data` (MessagePack). Use `OpenVFS::PlaceHolderAttributes`:

* `create(path, etag, fileId, size)` returns attributes in state `DeHydrated`; `toData()` serializes them; `fromAttributes(path)` reads them.
* `size` is the remote size and is reported as `st_size` by the FUSE layer. `user.openvfs.realsize` returns the on-disk size.
* `fileId` is passed back in `V2/HYDRATE_FILE`.
* States: `Hydrated`, `DeHydrated`, `Hydrating`. Pin states: `Unspecified`, `OnlineOnly`, `AlwaysLocal`, `Inherited`, `Excluded`.
* `validate()`: hydrated requires `size == 0`; dehydrated requires `realSize() == 0`.
* Files without the xattr count as hydrated.

Flows:

* **Create:** create an empty file, set the attributes.
* **Hydrate:** download, replace the placeholder, update attributes to `Hydrated`.
* **Dehydrate:** truncate to 0, set attributes to `DeHydrated` with the remote size.

The daemon lets the client bypass hydration by PID (reported in `VERSION`). Access must come from a thread of that process; child processes are not covered.

## Socket API

openVFS talks to the client over the local, unauthenticated Unix socket API, which is also used by the OpenCloud and Nextcloud clients for file manager integration.
Messages are newline-terminated lines of the form `COMMAND:<payload>`. The stream may be fragmented or batched; openVFS reassembles it. Lines over 100 KiB without a newline are dropped.

### `VERSION`

Sent on startup. Expected reply:

```
VERSION:<client-version>:<api-version>:<pid>
```

Exactly three fields are required. Without the PID the client's own file access is not bypassed, which can deadlock a hydration.

### `V2/HYDRATE_FILE`

Sent when an application opens a dehydrated file:

```
V2/HYDRATE_FILE:{"id":"<n>","arguments":{"file":"<abs path>","fileId":"<id>","requester":"<app>"}}
```

`id` is a number encoded as a string. Reply once the download has finished:

```
V2/HYDRATE_FILE_RESULT:{"id":"<n>","arguments":{"status":"OK"}}
```

* `arguments.status`: `OK` for success, anything else is a failure.
* `arguments.error`: optional string; if present the request fails.

The file must be fully hydrated, with attributes updated, before the reply is sent: openVFS opens it right after. Requests are concurrent (one per blocked `open()`); match replies by `id`. Unknown or malformed replies are logged and dropped.

| Outcome | `open()` result |
|---|---|
| `status: OK` | succeeds |
| error reply or send failure | `EIO` |
| no reply within `hydrationTimeoutSeconds` | `ETIMEDOUT` |

### `V2/DEHYDRATE_FILE`

Asks the client for permission to dehydrate a file:

```
V2/DEHYDRATE_FILE:{"id":"<n>","arguments":{"file":"<abs path>","fileId":"<id>","requester":"openvfs"}}
```

Reply once the decision is made:

```
V2/DEHYDRATE_FILE_RESULT:{"id":"<n>","arguments":{"status":"OK"}}
```

* `arguments.status`: `OK` permits the dehydration, anything else refuses it for this file.
* `arguments.error`: the client cannot answer such requests at the moment, for example because it is offline. openVFS stops asking for now.

Only the client knows whether the content is safe on the server. Reply `OK` only if the file has no local changes, is not being transferred and can be downloaded again. No reply within 30 seconds counts as an error, and a later reply is ignored.

openVFS dehydrates the file itself: it sets the placeholder attributes to `DeHydrated` with the size of the content, truncates the file and keeps its modification time. It leaves the file alone if it was opened, modified or pinned while the client decided. The client must not change the file or its attributes in response to this message.

### `V2/DEHYDRATE_FILE_COMPLETION`

Sent after a permitted file was dehydrated, with the same arguments as `V2/DEHYDRATE_FILE`. Update the state of the file in the database of the client. No reply is expected.

## Restricting File Open

Thumbnailers and indexers open files and would download everything, defeating the purpose of openVFS. In `open()`, openVFS checks the caller against `ignoreApps` (see above) and returns `EPERM` for a dehydrated file.

### Dolphin

`KIO::PreviewJob` checks `KMountPoint` and skips slow mounts, which includes FUSE, so no files are opened for thumbnails. Remaining issue: a right click on a file opens it and triggers a download.

### Nautilus

GNOME does not flag the FUSE mount as remote, so Nautilus opens every file once to thumbnail it. Thumbnails are cached per the
[freedesktop spec](https://specifications.freedesktop.org/thumbnail/latest-single/), so later access does not open the file. Two options:

1. Block Nautilus via `ignoreApps`: nothing is downloaded, but there are no thumbnails and copying within Nautilus fails.
2. Allow Nautilus: new files are downloaded once and thumbnailed, copying works, and thumbnails stay in the cache after dehydration.
