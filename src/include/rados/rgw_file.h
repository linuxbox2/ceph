// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:nil -*-
// vim: ts=8 sw=2 sts=2 expandtab

/*
 * convert RGW commands to file commands
 *
 * Copyright (C) 2015 Red Hat, Inc.
 *
 * This is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License version 2.1, as published by the Free Software
 * Foundation.  See file COPYING.
 *
 */
#ifndef RADOS_RGW_FILE_H
#define RADOS_RGW_FILE_H

#include <sys/stat.h>
#include <sys/types.h>
#include <sys/uio.h>   /* struct iovec, for rgw_readv/rgw_writev */
#include <stdint.h>
#include <stdbool.h>

#include "librgw.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LIBRGW_FILE_VER_MAJOR 1
#define LIBRGW_FILE_VER_MINOR 8
#define LIBRGW_FILE_VER_EXTRA 0

#define LIBRGW_FILE_VERSION(maj, min, extra) ((maj << 16) + (min << 8) + extra)
#define LIBRGW_FILE_VERSION_CODE LIBRGW_FILE_VERSION(LIBRGW_FILE_VER_MAJOR, LIBRGW_FILE_VER_MINOR, LIBRGW_FILE_VER_EXTRA)

/*
 * Flags
 *
 * Every call takes a uint32_t flags as its last argument, and each call has
 * its *own* namespace of flag values -- RGW_LOOKUP_FLAG_* for rgw_lookup(),
 * RGW_OPEN_FLAG_* for the open calls, and so on.  The values are small and
 * deliberately reused across namespaces, so a word from the wrong namespace
 * is not detectable by value:  passing RGW_LOOKUP_FLAG_DIR to rgw_open()
 * would read as RGW_OPEN_FLAG_V3.  Pass the namespace belonging to the call.
 *
 * Where a call defines only RGW_..._FLAG_NONE it takes no flags;  pass NONE.
 * Where a call defines real values, a _FLAG_MASK is given beside them and the
 * call rejects any bit outside it with -EINVAL, rather than letting an
 * unexpected bit reach the shared internals and change behaviour there.
 *
 * Two calls share a namespace by intent, because they share an
 * implementation:  rgw_open() and rgw_open2() both take RGW_OPEN_FLAG_*, and
 * rgw_close() and rgw_close2() both take RGW_CLOSE_FLAG_*.
 */

/*
 * object types
 */
enum rgw_fh_type {
  RGW_FS_TYPE_NIL = 0,
  RGW_FS_TYPE_FILE,
  RGW_FS_TYPE_DIRECTORY,
  RGW_FS_TYPE_SYMBOLIC_LINK,
};

/*
 * dynamic allocated handle to support nfs handle
 */

/* content-addressable hash */
struct rgw_fh_hk {
  uint64_t bucket;
  uint64_t object;
};

struct rgw_file_handle
{
  /* content-addressable hash */
  struct rgw_fh_hk fh_hk;
  void *fh_private; /* librgw private data */
  /* object type */
  enum rgw_fh_type fh_type;
};

struct rgw_fs
{
  librgw_t rgw;
  void *fs_private;
  struct rgw_file_handle* root_fh;
};


/* XXX mount info hypothetical--emulate Unix, support at least
 * UUID-length fsid */
struct rgw_statvfs {
    uint64_t  f_bsize;    /* file system block size */
    uint64_t  f_frsize;   /* fragment size */
    uint64_t     f_blocks;   /* size of fs in f_frsize units */
    uint64_t     f_bfree;    /* # free blocks */
    uint64_t     f_bavail;   /* # free blocks for unprivileged users */
    uint64_t     f_files;    /* # inodes */
    uint64_t     f_ffree;    /* # free inodes */
    uint64_t     f_favail;   /* # free inodes for unprivileged users */
    uint64_t     f_fsid[2];     /* file system ID */
    uint64_t     f_flag;     /* mount flags */
    uint64_t     f_namemax;  /* maximum filename length */
};


void rgwfile_version(int *major, int *minor, int *extra);

/*
  lookup object by name (POSIX style)
*/
#define RGW_LOOKUP_FLAG_NONE    0x0000
#define RGW_LOOKUP_FLAG_CREATE  0x0001
#define RGW_LOOKUP_FLAG_RCB     0x0002 /* readdir callback hint */
#define RGW_LOOKUP_FLAG_DIR     0x0004
#define RGW_LOOKUP_FLAG_FILE    0x0008

#define RGW_LOOKUP_FLAG_MASK \
  (RGW_LOOKUP_FLAG_CREATE|RGW_LOOKUP_FLAG_RCB|RGW_LOOKUP_FLAG_DIR| \
   RGW_LOOKUP_FLAG_FILE)

#define RGW_LOOKUP_TYPE_FLAGS \
  (RGW_LOOKUP_FLAG_DIR|RGW_LOOKUP_FLAG_FILE)

int rgw_lookup(struct rgw_fs *rgw_fs,
	      struct rgw_file_handle *parent_fh, const char *path,
	      struct rgw_file_handle **fh,
	      struct stat *st, uint32_t mask, uint32_t flags);

/*
  lookup object by handle (NFS style)
*/
int rgw_lookup_handle(struct rgw_fs *rgw_fs, struct rgw_fh_hk *fh_hk,
		      struct rgw_file_handle **fh, uint32_t flags);

/*
 * release file handle
 */
#define RGW_FH_RELE_FLAG_NONE   0x0000

int rgw_fh_rele(struct rgw_fs *rgw_fs, struct rgw_file_handle *fh,
		uint32_t flags);

/*
 attach rgw namespace
*/
#define RGW_MOUNT_FLAG_NONE     0x0000

int rgw_mount(librgw_t rgw, const char *uid, const char *key,
	      const char *secret, struct rgw_fs **rgw_fs,
	      uint32_t flags);

int rgw_mount2(librgw_t rgw, const char *uid, const char *key,
               const char *secret, const char *root, struct rgw_fs **rgw_fs,
               uint32_t flags);

/*
 attach rgw namespace, with the export's options

 fsio_delivery:  how an FSIO change made through this mount reaches the
 other FSIO gateways (FSIO design 4.4).  RELAXED, the default:  within
 the coalescing window and a message's latency.  RELIABLE:  a changing
 call returns only after every live FSIO gateway has applied it, its
 cached view dropped and its up-call made.  Every mount of a bucket in
 the process has one mode, "/" counting as every bucket:  a mount whose
 mode differs from a live one's returns -EINVAL.

 args may be NULL, for the defaults.  Later options extend
 rgw_mount_args with a version bump.
*/
#define RGW_FSIO_DELIVERY_RELAXED   0
#define RGW_FSIO_DELIVERY_RELIABLE  1

struct rgw_mount_args
{
  uint32_t fsio_delivery;	/* RGW_FSIO_DELIVERY_* */
};

int rgw_mount3(librgw_t rgw, const char *uid, const char *key,
               const char *secret, const char *root,
               const struct rgw_mount_args *args, struct rgw_fs **rgw_fs,
               uint32_t flags);

/*
 register invalidate callbacks
*/
#define RGW_REG_INVALIDATE_FLAG_NONE    0x0000

typedef void (*rgw_fh_callback_t)(void *handle, struct rgw_fh_hk fh_hk);

int rgw_register_invalidate(struct rgw_fs *rgw_fs, rgw_fh_callback_t cb,
			    void *arg, uint32_t flags);

/*
 register update callbacks:  after librgw changes an object's attributes
 itself (an FSIO publish, at the close that made it), the values
 rgw_getattr2() would now return, so a cache can install them without
 asking;  change as rgw_getattr2() returns it, 0 for none.  Called with no
 librgw lock held.  With none registered, the invalidate callback is
 called instead
*/
#define RGW_REG_UPDATE_FLAG_NONE    0x0000

typedef void (*rgw_fh_update_callback_t)(void *handle, struct rgw_fh_hk fh_hk,
					 const struct stat *st,
					 uint64_t change);

int rgw_register_update(struct rgw_fs *rgw_fs, rgw_fh_update_callback_t cb,
			void *arg, uint32_t flags);

/*
 register lock and delegation event callbacks (FSIO_LOCKING_DESIGN.md
 §7.6):  GRANT, a queued lock granted (its cookie the caller's, from
 rgw_lock);  AVAILABLE, a queued RGW_LOCK_NOTIFY request may now be
 granted (its cookie the caller's;  nothing is held:  ask again);
 RECALL, return a delegation (its client_id the holder's).
 Delivered on a dedicated librgw thread holding no librgw lock, so the
 callback may call into librgw;  one at a time, in order per file.  The
 callback returns 0 when it takes the event, -ENOENT when it knows no such
 request or delegation, and librgw then releases it;  with none
 registered, the same as -ENOENT.  Registering again replaces the
 callback;  a NULL callback unregisters.  Return quickly:  queue the work
*/
#define RGW_LOCK_EVENT_GRANT     1
#define RGW_LOCK_EVENT_RECALL    2
#define RGW_LOCK_EVENT_AVAILABLE 3

struct rgw_lock_event {
  uint32_t event;		/* RGW_LOCK_EVENT_* */
  struct rgw_fh_hk fh_hk;	/* the file */
  void *cookie;			/* GRANT, AVAILABLE:  the caller's, from
				   rgw_lock */
  uint64_t client_id;		/* RECALL:  whose delegation */
};

typedef int (*rgw_lock_event_cb)(void *arg, const struct rgw_lock_event *ev);

#define RGW_REG_LOCK_EVENTS_FLAG_NONE    0x0000

int rgw_register_lock_events(struct rgw_fs *rgw_fs, rgw_lock_event_cb cb,
			     void *arg, uint32_t flags);


/*
 detach rgw namespace
*/
#define RGW_UMOUNT_FLAG_NONE    0x0000

/* every per-open open_fd (rgw_open2() without RGW_OPEN_FLAG_V3) is
   released with rgw_release2() first */
int rgw_umount(struct rgw_fs *rgw_fs, uint32_t flags);


/*
  get filesystem attributes
*/
#define RGW_STATFS_FLAG_NONE     0x0000

int rgw_statfs(struct rgw_fs *rgw_fs,
	       struct rgw_file_handle *parent_fh,
	       struct rgw_statvfs *vfs_st,
	       uint32_t flags);


/* XXX (get|set)attr mask bits */
#define RGW_SETATTR_MODE   1
#define RGW_SETATTR_UID    2
#define RGW_SETATTR_GID    4
#define RGW_SETATTR_MTIME  8
#define RGW_SETATTR_ATIME 16
#define RGW_SETATTR_SIZE  32
#define RGW_SETATTR_CTIME 64

/*
  create file
*/
#define RGW_CREATE_FLAG_NONE     0x0000

int rgw_create(struct rgw_fs *rgw_fs, struct rgw_file_handle *parent_fh,
	       const char *name, struct stat *st, uint32_t mask,
	       struct rgw_file_handle **fh, uint32_t posix_flags,
	       uint32_t flags);

/*
  create a symbolic link
 */
#define RGW_CREATELINK_FLAG_NONE     0x0000
int rgw_symlink(struct rgw_fs *rgw_fs, struct rgw_file_handle *parent_fh,
               const char *name, const char *link_path, struct stat *st, 
               uint32_t mask, struct rgw_file_handle **fh, uint32_t posix_flags,
               uint32_t flags);

/*
  create a new directory
*/
#define RGW_MKDIR_FLAG_NONE      0x0000

int rgw_mkdir(struct rgw_fs *rgw_fs,
	      struct rgw_file_handle *parent_fh,
	      const char *name, struct stat *st, uint32_t mask,
	      struct rgw_file_handle **fh, uint32_t flags);

/*
  rename object
*/
#define RGW_RENAME_FLAG_NONE      0x0000
/* Move only the current version, discarding the object's history.  Needed
 * to move a versioned object into a bucket which cannot hold versions;
 * without it such a rename is refused rather than silently losing history.
 * Intended to be bound as export policy, not requested per operation --
 * rename(2) has no way to ask for it, so no filesystem client can. */
#define RGW_RENAME_FLAG_SLICE_VERSIONS 0x0001

#define RGW_RENAME_FLAG_MASK (RGW_RENAME_FLAG_SLICE_VERSIONS)

int rgw_rename(struct rgw_fs *rgw_fs,
	       struct rgw_file_handle *olddir, const char* old_name,
	       struct rgw_file_handle *newdir, const char* new_name,
	       uint32_t flags);

/*
  remove file or directory.  rgw_unlink, rgw_unlink2, rgw_rename (either
  name), rgw_truncate and rgw_setattr of the size (FSIO_LOCKING_DESIGN.md
  §9, R6):  -EBUSY while the file holds lock state of a dead gateway whose
  reclaim window has not ended, so its clients reclaim the file as they
  left it:  retry later.  All but the size changes (§6.3):  -EAGAIN while a
  client of another gateway holds a delegation of the file, which is
  recalled:  retry later
*/
#define RGW_UNLINK_FLAG_NONE      0x0000

int rgw_unlink(struct rgw_fs *rgw_fs,
	       struct rgw_file_handle *parent_fh, const char* path,
	       uint32_t flags);

/*
  Per-call facts a caller may pass.  Optional throughout:  a NULL context,
  or a zero field, means "unknown".  Zero the structure and set what you
  know.  Versioned with the interface as a whole, as rgw_open_args is.

  client_tag
      An opaque identity of the client a call is made for, stable for that
      client -- for instance a hash of its address and the caller's uid.
      librgw only compares tags for equality.  It decides two things
      today, for a file whose global open (RGW_OPEN_FLAG_V3, below) holds
      a write session as its last writer.  An unlink discards that session
      if no two different tags wrote to it and the remover's tag is zero or
      is the one writer's;  otherwise the session is published before the
      unlink.  A rename publishes that session first under the same test;
      otherwise it fails with -EPERM, as for any file open for writing.  A
      caller which never sets a tag is treated as one writer throughout, so
      its unlinks discard and its renames publish.
*/
struct rgw_call_ctx
{
  uint64_t client_tag;
  /* nonzero:  the caller is privileged (CAP_FSETID);  a write by one that
     is not clears the setuid and setgid bits as a local write would
     (FSIO_RADOS_DESIGN.md §4.6).  A NULL rgw_call_ctx is privileged */
  uint32_t privileged;
};

/* rgw_unlink, with the remover's rgw_call_ctx (NULL:  unknown) */
int rgw_unlink2(struct rgw_fs *rgw_fs,
		struct rgw_file_handle *parent_fh, const char* path,
		const struct rgw_call_ctx* ctx, uint32_t flags);

/* rgw_rename, with the renamer's rgw_call_ctx (NULL:  unknown) */
int rgw_rename2(struct rgw_fs *rgw_fs,
		struct rgw_file_handle *olddir, const char* old_name,
		struct rgw_file_handle *newdir, const char* new_name,
		const struct rgw_call_ctx* ctx, uint32_t flags);

/*
 * object versions (S3 versioning), for librgw clients beyond NFS
 */
#define RGW_VERSIONING_ENABLED    0x0001
#define RGW_VERSIONING_SUSPENDED  0x0002

/* turn a bucket's versioning on, or suspend it, as S3's
 * PutBucketVersioning does */
int rgw_set_versioning(struct rgw_fs *rgw_fs,
		       struct rgw_file_handle *bucket_fh,
		       uint32_t status, uint32_t flags);

/* an object version, or a common prefix when a delimiter is given;  a
 * callback returns false to stop */
typedef bool (*rgw_version_cb)(const char *name, const char *version_id,
			       bool is_latest, bool is_delete_marker,
			       uint64_t size, void *arg);
typedef bool (*rgw_prefix_cb)(const char *common_prefix, void *arg);

/* S3's ListObjectVersions:  versions newest first per key, keys in
 * order, at most max entries (0:  the server's default).  The next page
 * starts after the last entry returned:  pass its name and version id
 * as key_marker and version_id_marker.  *truncated is set when there is
 * one.  prefix, delimiter and the markers may be NULL;  prefix_cb may be
 * NULL when there is no delimiter. */
int rgw_list_versions(struct rgw_fs *rgw_fs,
		      struct rgw_file_handle *bucket_fh,
		      const char *prefix, const char *delimiter,
		      const char *key_marker, const char *version_id_marker,
		      uint32_t max,
		      rgw_version_cb cb, rgw_prefix_cb prefix_cb, void *arg,
		      bool *truncated, uint32_t flags);

/* remove one version, as S3's DELETE ?versionId= does;  "null" names the
 * null version.  Returns -ENOENT for a version that does not exist, where
 * S3 returns 204. */
int rgw_unlink_version(struct rgw_fs *rgw_fs,
		       struct rgw_file_handle *bucket_fh, const char *name,
		       const char *version_id, uint32_t flags);

/*
    read  directory content
*/
typedef int (*rgw_readdir_cb)(const char *name, void *arg, uint64_t offset,
			       struct stat *st, uint32_t mask,
			       uint32_t flags);

#define RGW_READDIR_FLAG_NONE      0x0000
#define RGW_READDIR_FLAG_DOTDOT    0x0001 /* send dot names */

#define RGW_READDIR_FLAG_MASK (RGW_READDIR_FLAG_DOTDOT)

int rgw_readdir(struct rgw_fs *rgw_fs,
		struct rgw_file_handle *parent_fh, uint64_t *offset,
		rgw_readdir_cb rcb, void *cb_arg, bool *eof,
		uint32_t flags);

/* enumeration continuing from name */
int rgw_readdir2(struct rgw_fs *rgw_fs,
		 struct rgw_file_handle *parent_fh, const char *name,
		 rgw_readdir_cb rcb, void *cb_arg, bool *eof,
		 uint32_t flags);

/* project offset of dirent name */
#define RGW_DIRENT_OFFSET_FLAG_NONE 0x0000

int rgw_dirent_offset(struct rgw_fs *rgw_fs,
		      struct rgw_file_handle *parent_fh,
		      const char *name, int64_t *offset,
		      uint32_t flags);

/*
   get unix attributes for object
*/
#define RGW_GETATTR_FLAG_NONE      0x0000

int rgw_getattr(struct rgw_fs *rgw_fs,
		struct rgw_file_handle *fh, struct stat *st,
		uint32_t flags);

/*
   the overwrite access check (FSIO):  while an unpublished overwrite of
   the object's published content is under way, read and execute access
   must be allowed by the identity it began under as well as by the
   current attributes.  Returns 1 and fills `id` when one applies to this
   handle, 0 when none does (none under way, or this handle writes it),
   -errno on error.  Every member is reported:  one the object had no key
   for when the overwrite began is the default a handle shows for none.
   The caller's credentials are its own to squash.  Lock-free
*/
#define RGW_OVERWRITE_FLAG_NONE    0x0000

#define RGW_OVERWRITE_UID          0x0001
#define RGW_OVERWRITE_GID          0x0002
#define RGW_OVERWRITE_MODE         0x0004

struct rgw_overwrite_identity {
  uint32_t mask;			/* RGW_OVERWRITE_UID, _GID, _MODE */
  uid_t uid;
  gid_t gid;
  mode_t mode;
};

int rgw_get_overwrite_identity(struct rgw_fs *rgw_fs,
			       struct rgw_file_handle *fh,
			       struct rgw_overwrite_identity *id,
			       uint32_t flags);

/*
   rgw_getattr, and the object's change value:  for a file FSIO serves,
   twice its head's RADOS mtime in ns (the current version's, versioned),
   so always even;  compared for equality only.  0 where librgw has none
   (a directory, a file FSIO does not serve):  the caller derives its own.
   change may be NULL.
*/
int rgw_getattr2(struct rgw_fs *rgw_fs,
		 struct rgw_file_handle *fh, struct stat *st,
		 uint64_t *change, uint32_t flags);

/*
   set unix attributes for object
*/
#define RGW_SETATTR_FLAG_NONE      0x0000

int rgw_setattr(struct rgw_fs *rgw_fs,
		struct rgw_file_handle *fh, struct stat *st,
		uint32_t mask, uint32_t flags);

/*
   truncate file
*/
#define RGW_TRUNCATE_FLAG_NONE     0x0000

int rgw_truncate(struct rgw_fs *rgw_fs,
		 struct rgw_file_handle *fh, uint64_t size,
		 uint32_t flags);

/*
   open file
*/
#define RGW_OPEN_FLAG_NONE         0x0000
#define RGW_OPEN_FLAG_CREATE       0x0001
#define RGW_OPEN_FLAG_V3           0x0002 /* ops have v3 semantics */
#define RGW_OPEN_FLAG_STATELESS    0x0002 /* alias it */
/*
 share denies (FSIO_LOCKING_DESIGN.md §7.5), ganesha's FSAL_O_DENY_* one
 for one:  enforced against other gateways' opens;  the caller checks its
 own.  DENY_WRITE does not refuse a write through the global open_fd
 (stateless I/O, NLM shares), DENY_WRITE_MAND (NFSv4 OPEN) does.  On a
 per-open open_fd only:  -EINVAL with RGW_OPEN_FLAG_V3.  A conflict is
 -RGW_ERR_SHARE_DENIED, the open not made.  Returned at the open_fd's
 close.  Without FSIO on the file they are the caller's alone
*/
#define RGW_OPEN_FLAG_DENY_READ       0x0004
#define RGW_OPEN_FLAG_DENY_WRITE      0x0008
#define RGW_OPEN_FLAG_DENY_WRITE_MAND 0x0010
#define RGW_OPEN_FLAG_DENY_MASK (RGW_OPEN_FLAG_DENY_READ|\
                                 RGW_OPEN_FLAG_DENY_WRITE|\
                                 RGW_OPEN_FLAG_DENY_WRITE_MAND)

/*
 an SMB handle's open (FSIO_LOCKING_DESIGN.md §6.2):  its reads too are
 blocked by mandatory locks (RGW_LOCK_MANDATORY);  other opens' only write
 and change the size under them.  On a per-open open_fd only:  -EINVAL with
 RGW_OPEN_FLAG_V3
*/
#define RGW_OPEN_FLAG_SMB             0x0020

/*
 a reclaimed open (NFSv4 CLAIM_PREVIOUS, FSIO_LOCKING_DESIGN.md §9), of
 rgw_open_args.owner's open-owner:  the open it held on the file through
 a dead gateway (this gateway's predecessor, or one whose reclaim window
 is open), with its share deny and its client's delegation there, taken
 over.  Every stateful NFSv4 open records its open-owner for this, not
 waited, so a gateway that dies before the record lands loses it.  Nothing
 recorded:  -RGW_ERR_NO_GRACE.  While that gateway's opens on the file
 still refuse it, -EAGAIN;  while the liveness watchers still list it, or
 its window is not yet open, -EBUSY:  reclaim again later.  On a per-open
 open_fd only:  -EINVAL with RGW_OPEN_FLAG_V3
*/
#define RGW_OPEN_FLAG_RECLAIM         0x0040

#define RGW_OPEN_FLAG_MASK (RGW_OPEN_FLAG_CREATE|RGW_OPEN_FLAG_V3|\
                            RGW_OPEN_FLAG_DENY_MASK|RGW_OPEN_FLAG_SMB|\
                            RGW_OPEN_FLAG_RECLAIM)

/*
 librgw's own error codes, for conditions no errno names, returned
 negated as errnos are.  From RGW_ERR_BASE up:  clear of the errnos, of
 RGW's internal codes and of the kernel's MAX_ERRNO;  a consumer that does
 not know one has an unknown error, never a wrong one.  Each call says
 which it returns
*/
#define RGW_ERR_BASE          0x10000
#define RGW_ERR_SHARE_DENIED  (RGW_ERR_BASE + 1)  /* a share deny refused it */
#define RGW_ERR_LOCKED        (RGW_ERR_BASE + 2)  /* a mandatory lock conflicts with the i/o */
#define RGW_ERR_NO_GRACE      (RGW_ERR_BASE + 3)  /* a reclaim with nothing to rebind */

int rgw_open(struct rgw_fs *rgw_fs, struct rgw_file_handle *fh,
	     uint32_t posix_flags, uint32_t flags);


typedef void* rgw_open_fd;

/*
  create disposition for rgw_open2
*/
#define RGW_CREATEMODE_NONE        0 /* do not create */
#define RGW_CREATEMODE_UNCHECKED   1 /* create, or open and apply attrs */
#define RGW_CREATEMODE_GUARDED     2 /* create, fail if it exists */
#define RGW_CREATEMODE_EXCLUSIVE   3 /* guarded, and attrs carry a verifier */
#define RGW_CREATEMODE_EXCLUSIVE41 4 /* exclusive, verifier separate from attrs */

/*
  encodings an access-control list may arrive in.  reserved:  none is
  accepted yet, and a non-empty acl is refused rather than ignored
*/
#define RGW_ACL_ENCODING_NONE      0
#define RGW_ACL_ENCODING_NFS4      1 /* XDR nfsace4 */
#define RGW_ACL_ENCODING_POSIX     2 /* POSIX.1e */
#define RGW_ACL_ENCODING_RGW       3 /* RGWAccessControlPolicy */

/*
  Optional arguments to rgw_open2.

  Carries no version of its own.  This interface is versioned as a whole --
  LIBRGW_FILE_VER_MAJOR/MINOR/EXTRA at compile time, rgwfile_version() at
  run time -- and a consumer is expected to build against the header
  belonging to the library it links, as it already must for every other
  structure here.  Adding a field to this one is an interface change like
  any other, not something to be negotiated per call.

  Zero the structure and set what you need.  Every member is independent:
  none of them is selected by createmode, which is why this is a flat
  structure rather than a tagged union.  When to set each:

  createmode
      The create disposition.  Leave it zero (RGW_CREATEMODE_NONE) to open
      without creating, in which case RGW_OPEN_FLAG_CREATE and O_EXCL decide
      as they always did.  Set it to make the disposition explicit, and it
      governs instead.  Note UNCHECKED does not truncate:  ask for that with
      RGW_SETATTR_SIZE below, or with O_TRUNC in posix_flags.

  attr_mask, attrs
      Set together or not at all -- a mask with no attrs is -EINVAL.  These
      are the attributes the object should have, applied while a created
      object is still invisible under its name, so a second caller never
      observes it without them.  Meaningful for *any* createmode, not only a
      creating one:  UNCHECKED applies them to an object that already
      existed.

      RGW_SETATTR_SIZE here is a data operation, applied after any O_TRUNC,
      so an explicit size wins over the flag.

      For an exclusive create this is also how the verifier arrives:  the
      caller folds it into atime and mtime (as ganesha's
      set_common_verifier() does) and sets RGW_SETATTR_ATIME|RGW_SETATTR_MTIME.
      Those two are stored and returned byte-exact, so do not expect server
      time to be substituted for them.  They survive until the first write,
      which moves mtime as it would on any filesystem -- long enough for a
      retransmitted create, which arrives before the client's writes.

  attrs_out
      Set it to receive the resulting attributes, NULL if you do not want
      them.  Independent of everything above:  useful on a plain open as well
      as a create, and it saves a following rgw_getattr() since these were
      just written.

  change_out
      Set it to receive the change value with them, as rgw_getattr2()
      returns it;  NULL if you do not want it.

  acl, acl_len, acl_encoding
      Reserved.  A non-empty ACL is refused with -ENOTSUP rather than
      ignored, because a caller which believes it set one must not be told
      the open succeeded.  Leave all three zero.  The encoding enum records
      the intended alternatives (NFSv4 XDR, POSIX.1e, RGW's own policy);
      which are accepted, and what RGW stores natively, is unsettled.
*/
struct rgw_state_owner;

struct rgw_open_args
{
  uint32_t createmode;   /* RGW_CREATEMODE_*;  zero means "do not create" */
  uint32_t attr_mask;    /* RGW_SETATTR_* describing which of *attrs to use */
  struct stat* attrs;    /* IN:  attributes to apply;  NULL if attr_mask==0 */
  struct stat* attrs_out; /* OUT: resulting attributes;  NULL if not wanted */
  uint64_t* change_out;  /* OUT: the change value, as rgw_getattr2's;  NULL if not wanted */
  void* acl;             /* reserved -- must be NULL */
  uint32_t acl_len;      /* reserved -- must be 0 */
  uint32_t acl_encoding; /* reserved -- must be RGW_ACL_ENCODING_NONE */
  /* the open's owner (an NFSv4 open owner, an SMB client), whose client
     its share denies are kept under;  required with RGW_OPEN_FLAG_DENY_*,
     and kept for the open's rgw_reopen2.  NULL:  none */
  const struct rgw_state_owner* owner;
};

/*
  args may be NULL, in which case the create disposition is taken from
  RGW_OPEN_FLAG_CREATE and O_EXCL as it always was.  When
  args->createmode is not RGW_CREATEMODE_NONE it governs instead.

  With RGW_OPEN_FLAG_V3 the call returns the file's global open:  one
  stateless open per file, shared by every caller and every V3 open of it,
  for a protocol with no open or close of its own (NFSv3, or NFSv4 I/O on
  an anonymous stateid).  Every V3 rgw_open2 of a file returns the same
  open_fd, valid for as long as the caller holds its reference on fh.
  librgw owns it:

    - it is only ever upgraded.  A V3 open asking for write makes it a
      writer;  one asking for read changes nothing, since another caller
      may be writing through it.
    - librgw finalizes it -- publishing a write session -- when it goes
      idle (rgw_nfs_stateless_finalize_secs after its last write, or after
      its last read if it is read-only), at umount, and at an unlink of the
      file (see rgw_call_ctx).  rgw_close2() on it finalizes it now.
    - finalized, the open_fd stays valid:  the next rgw_readv() or
      rgw_writev() on it opens it again, as read-only or read-write.
    - the caller never frees it:  rgw_release2() and rgw_reopen2() on it
      return -EINVAL.
*/
int rgw_open2(struct rgw_fs* rgw_fs, struct rgw_file_handle* fh,
              rgw_open_fd* open_fd /* OUT */,
              struct rgw_open_args* args,
              uint32_t posix_flags,
              uint32_t flags);

/*
   close file
*/

#define RGW_CLOSE_FLAG_NONE        0x0000
#define RGW_CLOSE_FLAG_RELE        0x0001
#define RGW_CLOSE_FLAG_DETACH      0x0002

#define RGW_CLOSE_FLAG_MASK (RGW_CLOSE_FLAG_RELE|RGW_CLOSE_FLAG_DETACH)

/*
  RGW_CLOSE_FLAG_DETACH declines to finalize on this close's account:
  the close does not publish, even when it returns the last write open.

  It is not an abort.  There is one mutable view of an object, shared by
  every open on it, so one writer's bytes are indistinguishable from
  another's and cannot be withdrawn.  What follows from that:

    - another writer is still open:  they publish the shared view when
      they close, including everything this caller wrote.  DETACH
      suppressed the trigger, nothing more.
    - this is the last open on the object:  no one else has a claim, so
      the view is discarded rather than published.  This is the only
      case in which DETACH abandons anything.
    - only readers remain:  nothing is published and nothing is
      discarded -- readers are reading that view, and taking it from
      them would be worse than leaving it.  It persists, unpublished,
      until a later writer finishes it or it is unlinked.

  The sense is pthread_detach()'s:  it changes who is responsible for
  finalizing, not whether the work happened.  A caller wanting
  transactional abort does not have it here;  only an intersecting
  unlink discards work another open is still holding.

  NOT YET IMPLEMENTED.  The flag is accepted and currently has no
  effect -- librgw finalizes by the ordinary rules.  Semantics were
  settled 2026-09-08 so that the meaning is fixed before a caller
  depends on it.
*/
  
int rgw_close(struct rgw_fs *rgw_fs, struct rgw_file_handle *fh,
	      uint32_t flags);

/*
  end the open's session, publishing its writes when it returns the file's
  last write open, as a close always has.  A per-open open_fd stays valid
  until rgw_release2():  i/o on it returns -EBADF, and another rgw_close2()
  returns 0.  On a global (RGW_OPEN_FLAG_V3) open_fd it finalizes the
  session, and the next i/o opens it again.
*/
int rgw_close2(rgw_open_fd open_fd, uint32_t flags);

/*
 who holds state:  an open, a lock or a delegation, as ganesha's
 state_owner_t (FSIO_LOCKING_DESIGN.md §7.1).  Integers
 are typed, and librgw encodes them in a fixed byte order;  opaque values
 are a pointer and a length, copied during the call, never kept by
 address.  -EINVAL for a length over RGW_STATE_OWNER_MAX, NULL with a
 non-zero length, or a field the owner type requires missing.  reclaim is
 the client's long-form identity (NFSv4 co_ownerid)
*/
#define RGW_STATE_OWNER_NFS4_LOCK    1
#define RGW_STATE_OWNER_NFS4_OPEN    2
#define RGW_STATE_OWNER_NFS4_CLIENT  3
#define RGW_STATE_OWNER_NLM          4
#define RGW_STATE_OWNER_SMB          5

#define RGW_STATE_OWNER_MAX          1024

struct rgw_state_owner {
  uint32_t owner_type;		/* RGW_STATE_OWNER_* */
  uint64_t client_id;		/* v4 clientid;  SMB numeric client part */
  uint64_t owner_id;		/* NLM svid;  SMB lock key */
  uint32_t client_len;
  const char *client;		/* NLM caller name;  SMB opaque client part */
  uint32_t owner_len;
  const char *owner;		/* lock_owner4/open_owner4;  SMB opaque */
  uint32_t reclaim_len;
  const char *reclaim;		/* the long-form identity (co_ownerid) */
};

/*
 a delegation on the file of a per-open open_fd (FSIO_LOCKING_DESIGN.md
 §7.4):  RGW_DELEG_READ or _WRITE for owner, an RGW_STATE_OWNER_NFS4_CLIENT
 with its client_id and reclaim;  RGW_DELEG_NONE returns it.  Granted
 against the file's delegations and other gateways' opens in one call;
 the caller checks its own clients.  0;  -EAGAIN, no delegation;  -EBUSY,
 no coordinator to write it;  -ENOLCK, the record's cap;  -EINVAL for the
 global open_fd;  -EBADF for a closed one.  Released when the open_fd
 closes.  A recall arrives as RGW_LOCK_EVENT_RECALL, to the mount that
 holds it;  the caller returns it with RGW_DELEG_NONE
*/
#define RGW_DELEG_NONE   0
#define RGW_DELEG_READ   1
#define RGW_DELEG_WRITE  2

#define RGW_DELEG_FLAG_NONE    0x0000

int rgw_deleg(struct rgw_fs *rgw_fs, struct rgw_file_handle *fh,
	      rgw_open_fd open_fd, const struct rgw_state_owner *owner,
	      uint32_t type, uint32_t flags);

/*
 a byte-range lock on the file of open_fd (FSIO_LOCKING_DESIGN.md §7.2,
 §7.3), for owner, which open_fd's open holds it under:  v4, the open the
 lock comes under;  NLM, the global open_fd;  SMB, the handle's.  op:
   RGW_LOCK_OP_LOCK    type over [offset, offset+length);  0 granted;
                       -EAGAIN a conflict, *conflict filled;  with
                       RGW_LOCK_WAIT, -EINPROGRESS:  queued, and one
                       RGW_LOCK_EVENT_GRANT with cookie follows;  with
                       RGW_LOCK_NOTIFY too, nothing is granted:  one
                       RGW_LOCK_EVENT_AVAILABLE follows once no held lock
                       conflicts, and the caller asks again (NFSv4's
                       polled blocking locks;  NLM's are granted)
   RGW_LOCK_OP_TEST    the same check, nothing taken, never queued;
                       answered from the record, no coordinator needed
   RGW_LOCK_OP_UNLOCK  the range released (POSIX:  whatever owner holds
                       there;  RGW_LOCK_WINDOWS:  the exact lock, -ENOENT
                       for none)
   RGW_LOCK_OP_CANCEL  cookie's queued request removed;  if granted
                       already, the range released (with RGW_LOCK_NOTIFY,
                       never:  nothing was granted);  0 either way, and no
                       event for cookie follows its return
 type RGW_LOCK_READ (shared) or RGW_LOCK_WRITE (exclusive).  Flags:
 RGW_LOCK_WINDOWS, [MS-FSA] semantics (the owner's, for all its locks);
 RGW_LOCK_MANDATORY, the owner's too:  its locks block i/o, which returns
 -RGW_ERR_LOCKED -- an exclusive lock other opens' writes and size changes,
 and reads on RGW_OPEN_FLAG_SMB opens;  a shared lock every open's writes,
 with WINDOWS its own.  Granted once every gateway with the file open
 checks its i/o against it, else -EBUSY:  so with WAIT it needs NOTIFY.  An
 unlock passes the flags its lock had;
 RGW_LOCK_TO_EOF, length ignored, POSIX only;  RGW_LOCK_WAIT.  Length 0
 is a zero-length lock (WINDOWS only).  -EBUSY:  no coordinator to write
 it:  retry;
 -ENOLCK:  the record's cap;  -EINVAL:  a bad range or flags;  -EBADF:  a
 closed open_fd.  A per-open open_fd's locks are released at its close;
 the global open_fd's only by UNLOCK.  conflict:  the lock first found in
 the way, no owner;  NULL allowed.
 RGW_LOCK_RECLAIM, with LOCK (FSIO_LOCKING_DESIGN.md §9):  a lock the
 owner held through this gateway's predecessor (rgw_fsio_node_id), whose
 matching owner -- the client's long-form identity (reclaim) or NLM
 caller name, and the owner bytes -- gives up the range in the same write
 that grants it (one range a call;  its other ranges stay held until
 reclaimed or its reclaim window ends).  No such owner holds the range,
 -RGW_ERR_NO_GRACE:  nothing to reclaim (NFS's NO_GRACE:  its reclaim
 window ended, or nothing of the owner's was held there).  While the
 liveness watchers still list
 that predecessor, -EBUSY:  reclaim again later, never a conflict
*/
#define RGW_LOCK_OP_LOCK      1
#define RGW_LOCK_OP_TEST      2
#define RGW_LOCK_OP_UNLOCK    3
#define RGW_LOCK_OP_CANCEL    4

#define RGW_LOCK_READ         1
#define RGW_LOCK_WRITE        2

#define RGW_LOCK_FLAG_NONE    0x0000
#define RGW_LOCK_MANDATORY    0x0001
#define RGW_LOCK_WINDOWS      0x0002
#define RGW_LOCK_WAIT         0x0004
#define RGW_LOCK_RECLAIM      0x0008 /* with LOCK:  a reclaim (§9) */
#define RGW_LOCK_TO_EOF       0x0010
#define RGW_LOCK_NOTIFY       0x0020 /* with WAIT, or CANCEL */

#define RGW_LOCK_CONFLICT_TO_EOF       0x0001
#define RGW_LOCK_CONFLICT_ZERO_LENGTH  0x0002

struct rgw_lock_conflict {
  uint32_t type;		/* RGW_LOCK_READ, _WRITE */
  uint64_t offset;
  uint64_t length;		/* 0 with a flag below */
  uint32_t flags;		/* RGW_LOCK_CONFLICT_* */
};

int rgw_lock(struct rgw_fs *rgw_fs, struct rgw_file_handle *fh,
	     rgw_open_fd open_fd, const struct rgw_state_owner *owner,
	     uint32_t op, uint32_t type, uint64_t offset, uint64_t length,
	     struct rgw_lock_conflict *conflict, void *cookie,
	     uint32_t flags);

/*
 the caller's grace period has ended (FSIO_LOCKING_DESIGN.md §9;  an NFS
 server's, after its clients' reclaims):  the lock state of this
 gateway's predecessors (rgw_fsio_node_id) that no client reclaimed is
 dropped, and each predecessor swept leaves the node's record.  One the
 liveness watchers still show alive, or not swept for an error, is swept
 by a later pass of librgw's own, once it can be.  0, or the first error
*/
#define RGW_GRACE_FLAG_NONE 0x0000

int rgw_grace_ended(librgw_t rgw, uint32_t flags);

/*
  free a per-open open_fd, closing it first if it is not closed.  Every
  i/o on it must have returned:  the caller orders its i/o before the
  release.  Every per-open open_fd is released before rgw_umount();  one
  still held at umount is reported, and using it afterwards is undefined.
  On a global open_fd returns -EINVAL, since librgw owns it.
*/
#define RGW_RELEASE_FLAG_NONE 0x0000

int rgw_release2(rgw_open_fd open_fd, uint32_t flags);

/*
  change the access mode of an open, without returning it

  An upgrade to write establishes the object's mutable view, since a
  reader may be bound to the published object.  A downgrade which
  returns the last write open publishes, exactly as closing it would:
  giving up write intent and closing both return it.
*/
/* the access mode comes from posix_flags;  flags carries the share denies
   (RGW_OPEN_FLAG_DENY_*), which replace the open's, as NFSv4's
   OPEN_DOWNGRADE changes both;  any other flag is -EINVAL, and so is a
   deny on an open made with no owner (rgw_open_args.owner).  A conflict
   is -RGW_ERR_SHARE_DENIED, the open unchanged */
int rgw_reopen2(rgw_open_fd open_fd, uint32_t posix_flags, uint32_t flags);

/*
   read data from file
*/
#define RGW_READ_FLAG_NONE 0x0000

int rgw_read(struct rgw_fs *rgw_fs,
	     struct rgw_file_handle *fh, uint64_t offset,
	     size_t length, size_t *bytes_read, void *buffer,
	     uint32_t flags);

int rgw_readv(rgw_open_fd open_fd,
              const struct iovec* iov, int iov_cnt,
              uint64_t offset, uint64_t* bytes_read,
              uint32_t flags);

/*
   read symbolic link
*/
#define RGW_READLINK_FLAG_NONE 0x0000

int rgw_readlink(struct rgw_fs *rgw_fs,
	     struct rgw_file_handle *fh, uint64_t offset,
	     size_t length, size_t *bytes_read, void *buffer,
	     uint32_t flags);

/*
   write data to file
*/
#define RGW_WRITE_FLAG_NONE      0x0000

int rgw_write(struct rgw_fs *rgw_fs,
	      struct rgw_file_handle *fh, uint64_t offset,
	      size_t length, size_t *bytes_written, void *buffer,
	      uint32_t flags);

int rgw_writev(rgw_open_fd open_fd,
               const struct iovec* iov, int iov_cnt,
               uint64_t offset, uint64_t* bytes_written,
               uint32_t flags);

/* rgw_writev, with the writer's rgw_call_ctx (NULL:  unknown) */
int rgw_writev2(rgw_open_fd open_fd,
                const struct iovec* iov, int iov_cnt,
                uint64_t offset, uint64_t* bytes_written,
                const struct rgw_call_ctx* ctx, uint32_t flags);
/*
   sync written data
*/
#define RGW_FSYNC_FLAG_NONE        0x0000

int rgw_fsync(struct rgw_fs *rgw_fs, struct rgw_file_handle *fh,
	      uint32_t flags);

/*
   NFS commit operation
*/

#define RGW_COMMIT_FLAG_NONE        0x0000

int rgw_commit(struct rgw_fs *rgw_fs, struct rgw_file_handle *fh,
	       uint64_t offset, uint64_t length, uint32_t flags);

/*
  extended attributes
 */
typedef struct rgw_xattrstr
{
  char *val;
  uint32_t len;
} rgw_xattrstr;

typedef struct rgw_xattr
{
  rgw_xattrstr key;
  rgw_xattrstr val;
} rgw_xattr;

typedef struct rgw_xattrlist
{
  rgw_xattr *xattrs;
  uint32_t xattr_cnt;
} rgw_xattrlist;

#define RGW_GETXATTR_FLAG_NONE      0x0000

typedef int (*rgw_getxattr_cb)(rgw_xattrlist *attrs, void *arg,
			       uint32_t flags);

int rgw_getxattrs(struct rgw_fs *rgw_fs, struct rgw_file_handle *fh,
		  rgw_xattrlist *attrs, rgw_getxattr_cb cb, void *cb_arg,
		  uint32_t flags);

#define RGW_LSXATTR_FLAG_NONE       0x0000
/* returned by the caller's rgw_xattrlist_cb to stop enumeration;  it is not
 * an input to rgw_lsxattrs(), which takes no flags */
#define RGW_LSXATTR_FLAG_STOP       0x0001

int rgw_lsxattrs(struct rgw_fs *rgw_fs, struct rgw_file_handle *fh,
		 rgw_xattrstr *filter_prefix /* unimplemented for now */,
		 rgw_getxattr_cb cb, void *cb_arg, uint32_t flags);

#define RGW_SETXATTR_FLAG_NONE      0x0000

int rgw_setxattrs(struct rgw_fs *rgw_fs, struct rgw_file_handle *fh,
		 rgw_xattrlist *attrs, uint32_t flags);

#define RGW_RMXATTR_FLAG_NONE       0x0000

int rgw_rmxattrs(struct rgw_fs *rgw_fs, struct rgw_file_handle *fh,
		 rgw_xattrlist *attrs, uint32_t flags);

#ifdef __cplusplus
}
#endif

#endif /* RADOS_RGW_FILE_H */
