#include <kern/debug.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <mach/kmod.h>
#include <mach/mach_types.h>
#include <sys/dirent.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/proc.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/ubc.h>
#include <sys/uio.h>
#include <sys/unistd.h>
#include <sys/vnode.h>
#include <sys/vnode_if.h>
#include <sys/xattr.h>
#include <miscfs/fifofs/fifo.h>
#include <IOKit/IOLib.h>

#include "tmpfs.h"

void memset_pattern16(void *data, const void *pattern, size_t len);

#define ROOT_ID 2
#define CHUNK_SIZE (64 * 1024)
#define HASH_SIZE 1024
#define DOT_ENTRIES 2
#define WRITE_SIZE (256 * 1024)
#define MAX_XATTR (64 * 1024 * 1024)
#define LIST_SIZE (32 * 1024)

/* What mount_tmpfs passes. */
struct mount_arguments {
	uint64_t pages;
	uint64_t nodes;
	uint8_t ignore_case;
};

struct volume {
	bool ignore_case;
	struct tmpfs *fs;
	lck_mtx_t *lock;
	lck_mtx_t *nodes_lock;
	struct node *nodes[HASH_SIZE];
	uint32_t fsid;
};

struct node {
	struct node *next;
	struct volume *volume;
	vnode_t vp;
	uint32_t vid;
	bool busy;
	bool wanted;
	bool orphan;
	bool gone;
	lck_rw_t *lock;
	struct tmpfs_attributes attributes;
};

static lck_grp_t *lock_group;
static vfstable_t registration;
static int (**vnode_ops)(void *);
static int (**fifo_ops)(void *);

void *
tmpfs_alloc(size_t size)
{
	return IOMalloc(size);
}

void
tmpfs_free(void *data, size_t size)
{
	IOFree(data, size);
}

void
tmpfs_panic(void)
{
	panic("tmpfs: internal error");
}

void
memset_pattern16(void *data, const void *pattern, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		((volatile char *)data)[i] = ((const char *)pattern)[i % 16];
	}
}

static uint64_t
now(void)
{
	struct timespec time;
	nanotime(&time);
	return (uint64_t)time.tv_sec * NSEC_PER_SEC + (uint64_t)time.tv_nsec;
}

static struct tmpfs *
enter(struct volume *volume)
{
	lck_mtx_lock(volume->lock);
	return volume->fs;
}

static int
leave(struct volume *volume, int error)
{
	lck_mtx_unlock(volume->lock);
	return error;
}

static struct node **
bucket(struct volume *volume, uint64_t id)
{
	return &volume->nodes[id % HASH_SIZE];
}

static void
unlink_node(struct node *node)
{
	struct node **link = bucket(node->volume, node->attributes.id);
	while (*link != node) {
		link = &(*link)->next;
	}
	*link = node->next;
}

static void
free_node(struct node *node)
{
	lck_rw_free(node->lock, lock_group);
	IOFree(node, sizeof(*node));
}

/* Reads the attributes again after a change. The volume is locked. */
static int
refresh(struct node *node)
{
	return tmpfs_attributes(node->volume->fs, node->attributes.id, &node->attributes);
}

static enum vtype
node_type(const struct node *node)
{
	switch (node->attributes.mode & S_IFMT) {
	case S_IFREG:
		return VREG;
	case S_IFDIR:
		return VDIR;
	case S_IFLNK:
		return VLNK;
	case S_IFIFO:
		return VFIFO;
	case S_IFSOCK:
		return VSOCK;
	default:
		return VNON;
	}
}

static int
make_vnode(struct node *node, mount_t mp, vnode_t parent, struct componentname *name)
{
	enter(node->volume);
	int error = leave(node->volume, refresh(node));
	if (error) {
		return error;
	}
	enum vtype type = node_type(node);
	if (type == VNON) {
		return ENOTSUP;
	}
	struct vnode_fsparam param = {
		.vnfs_mp = mp,
		.vnfs_vtype = type,
		.vnfs_str = "tmpfs",
		.vnfs_dvp = parent,
		.vnfs_fsnode = node,
		.vnfs_vops = type == VFIFO ? fifo_ops : vnode_ops,
		.vnfs_markroot = node->attributes.id == ROOT_ID,
		.vnfs_filesize = type == VREG ? (off_t)node->attributes.size : 0,
		.vnfs_cnp = name,
		.vnfs_flags = VNFS_ADDFSREF,
	};
	if (name == NULL || !(name->cn_flags & MAKEENTRY)) {
		param.vnfs_flags |= VNFS_NOCACHE;
	}
	return vnode_create(VNCREATE_FLAVOR, VCREATESIZE, &param, &node->vp);
}

static int
get_vnode(struct volume *volume, mount_t mp, uint64_t id, vnode_t parent, struct componentname *name, vnode_t *out)
{
	struct node *fresh = NULL;
	struct node *node;

	lck_mtx_lock(volume->nodes_lock);
again:
	for (node = *bucket(volume, id); node != NULL; node = node->next) {
		if (node->attributes.id == id) {
			break;
		}
	}
	if (node != NULL && node->busy) {
		node->wanted = true;
		msleep(node, volume->nodes_lock, PINOD, "tmpfs_node", NULL);
		goto again;
	}
	if (node != NULL) {
		vnode_t vp = node->vp;
		uint32_t vid = node->vid;
		lck_mtx_unlock(volume->nodes_lock);
		if (vnode_getwithvid(vp, vid) != 0) {
			lck_mtx_lock(volume->nodes_lock);
			goto again;
		}
		if (fresh != NULL) {
			free_node(fresh);
		}
		if (name != NULL && (name->cn_flags & MAKEENTRY)) {
			cache_enter(parent, vp, name);
		}
		*out = vp;
		return 0;
	}
	if (fresh == NULL) {
		lck_mtx_unlock(volume->nodes_lock);
		fresh = IOMalloc(sizeof(*fresh));
		if (fresh == NULL) {
			return ENOMEM;
		}
		bzero(fresh, sizeof(*fresh));
		fresh->volume = volume;
		fresh->attributes.id = id;
		fresh->busy = true;
		fresh->lock = lck_rw_alloc_init(lock_group, LCK_ATTR_NULL);
		lck_mtx_lock(volume->nodes_lock);
		goto again;
	}
	fresh->next = *bucket(volume, id);
	*bucket(volume, id) = fresh;
	lck_mtx_unlock(volume->nodes_lock);

	int error = make_vnode(fresh, mp, parent, name);

	lck_mtx_lock(volume->nodes_lock);
	fresh->busy = false;
	if (fresh->wanted) {
		wakeup(fresh);
	}
	if (error) {
		fresh->attributes.id = id;
		unlink_node(fresh);
		lck_mtx_unlock(volume->nodes_lock);
		free_node(fresh);
		return error;
	}
	fresh->vid = vnode_vid(fresh->vp);
	*out = fresh->vp;
	lck_mtx_unlock(volume->nodes_lock);
	return 0;
}

static struct tmpfs_name
name_in(vnode_t directory, const struct componentname *name)
{
	struct node *node = vnode_fsnode(directory);
	return (struct tmpfs_name){
		.directory = node->attributes.id,
		.text = name->cn_nameptr,
		.len = (size_t)name->cn_namelen,
	};
}

static int
op_lookup(struct vnop_lookup_args *ap)
{
	struct node *dir = vnode_fsnode(ap->a_dvp);
	struct componentname *name = ap->a_cnp;
	uint64_t id;

	*ap->a_vpp = NULLVP;
	if (name->cn_namelen == 1 && name->cn_nameptr[0] == '.') {
		int error = vnode_get(ap->a_dvp);
		if (error == 0) {
			*ap->a_vpp = ap->a_dvp;
		}
		return error;
	}
	if (name->cn_flags & ISDOTDOT) {
		return get_vnode(dir->volume, vnode_mount(ap->a_dvp), dir->attributes.parent, NULLVP, NULL, ap->a_vpp);
	}
	int cached = cache_lookup(ap->a_dvp, ap->a_vpp, name);
	if (cached != 0) {
		return cached == -1 ? 0 : cached;
	}
	struct tmpfs_name place = name_in(ap->a_dvp, name);
	struct tmpfs *fs = enter(dir->volume);
	int error = leave(dir->volume, tmpfs_lookup(fs, &place, &id));
	if (error == ENOENT) {
		if ((name->cn_flags & ISLASTCN) && (name->cn_nameiop == CREATE || name->cn_nameiop == RENAME)) {
			return EJUSTRETURN;
		}
		if ((name->cn_flags & MAKEENTRY) && name->cn_nameiop != CREATE) {
			cache_enter(ap->a_dvp, NULLVP, name);
		}
	}
	return error ? error : get_vnode(dir->volume, vnode_mount(ap->a_dvp), id, ap->a_dvp, name, ap->a_vpp);
}

static int
op_success(__unused void *ap)
{
	return 0;
}

static struct timespec
to_time(uint64_t nanoseconds)
{
	return (struct timespec){
		.tv_sec = (time_t)(nanoseconds / NSEC_PER_SEC),
		.tv_nsec = (long)(nanoseconds % NSEC_PER_SEC),
	};
}

static uint64_t
from_time(const struct timespec *time)
{
	return (uint64_t)time->tv_sec * NSEC_PER_SEC + (uint64_t)time->tv_nsec;
}

static int
op_getattr(struct vnop_getattr_args *ap)
{
	struct node *node = vnode_fsnode(ap->a_vp);
	struct tmpfs_attributes *from = &node->attributes;
	struct vnode_attr *va = ap->a_vap;
	bool directory = vnode_isdir(ap->a_vp);

	VATTR_RETURN(va, va_mode, from->mode);
	VATTR_RETURN(va, va_uid, from->uid);
	VATTR_RETURN(va, va_gid, from->gid);
	VATTR_RETURN(va, va_flags, from->flags);
	VATTR_RETURN(va, va_rdev, (dev_t)from->device);
	VATTR_RETURN(va, va_nlink, directory ? from->links + 2 : from->links);
	VATTR_RETURN(va, va_data_size, from->size);
	VATTR_RETURN(va, va_data_alloc, from->allocated);
	VATTR_RETURN(va, va_total_size, from->size);
	VATTR_RETURN(va, va_total_alloc, from->allocated);
	VATTR_RETURN(va, va_iosize, CHUNK_SIZE);
	VATTR_RETURN(va, va_create_time, to_time(from->created));
	VATTR_RETURN(va, va_modify_time, to_time(from->modified));
	VATTR_RETURN(va, va_change_time, to_time(from->changed));
	VATTR_RETURN(va, va_access_time, to_time(from->accessed));
	VATTR_RETURN(va, va_fileid, from->id);
	VATTR_RETURN(va, va_linkid, from->id);
	VATTR_RETURN(va, va_parentid, from->parent);
	VATTR_RETURN(va, va_fsid, node->volume->fsid);
	VATTR_RETURN(va, va_gen, 0);
	VATTR_RETURN(va, va_filerev, 0);
	VATTR_RETURN(va, va_encoding, 0);
	if (directory) {
		VATTR_RETURN(va, va_nchildren, from->links);
		VATTR_RETURN(va, va_dirlinkcount, 1);
	}
	return 0;
}

/* Pages past the end of the file are zeroed. */
static int
read_pages(struct node *node, uint64_t offset, char *pages, size_t len)
{
	size_t done = 0;
	struct tmpfs *fs = enter(node->volume);
	int error = leave(node->volume, tmpfs_read(fs, node->attributes.id, offset, pages, len, &done));
	bzero(pages + done, len - done);
	return error;
}

static int
read_file(vnode_t vp, uio_t uio)
{
	struct node *node = vnode_fsnode(vp);
	uint64_t size = node->attributes.size;
	char *bounce = NULL;
	int error = 0;
	while (error == 0 && uio_resid(uio) > 0 && (uint64_t)uio_offset(uio) < size) {
		uint64_t offset = (uint64_t)uio_offset(uio);
		uint64_t left = MIN((uint64_t)uio_resid(uio), size - offset);
		int want = (int)MIN(left, CHUNK_SIZE);
		bool resident = ubc_pages_resident(vp) != 0;
		if (resident) {
			/* Mapped pages are newer than the file. */
			int rest = want;
			error = cluster_copy_ubc_data(vp, uio, &rest, 0);
			if (error || rest != want) {
				continue;
			}
			want = MIN(want, (int)(PAGE_SIZE - offset % PAGE_SIZE));
		}
		if (bounce == NULL && (bounce = IOMalloc(CHUNK_SIZE)) == NULL) {
			return ENOMEM;
		}
		error = read_pages(node, offset, bounce, (size_t)want);
		if (error == 0) {
			error = uiomove(bounce, want, uio);
		}
	}
	if (bounce != NULL) {
		IOFree(bounce, CHUNK_SIZE);
	}
	return error;
}

static int
op_read(struct vnop_read_args *ap)
{
	struct node *node = vnode_fsnode(ap->a_vp);

	if (vnode_isdir(ap->a_vp)) {
		return EISDIR;
	}
	if (!vnode_isreg(ap->a_vp)) {
		return EPERM;
	}
	if (uio_offset(ap->a_uio) < 0) {
		return EINVAL;
	}
	lck_rw_lock_shared(node->lock);
	int error = read_file(ap->a_vp, ap->a_uio);
	lck_rw_unlock_shared(node->lock);
	return error;
}

static int
op_pagein(struct vnop_pagein_args *ap)
{
	struct node *node = vnode_fsnode(ap->a_vp);
	upl_size_t size = (upl_size_t)ap->a_size;
	upl_size_t valid = 0;
	vm_offset_t pages = 0;
	int error = EINVAL;

	if (ap->a_pl == NULL) {
		return EINVAL;
	}
	if (ap->a_f_offset >= 0 && (uint64_t)ap->a_f_offset < node->attributes.size) {
		valid = (upl_size_t)MIN((uint64_t)size, round_page_64(node->attributes.size - (uint64_t)ap->a_f_offset));
		error = ubc_upl_map(ap->a_pl, &pages) == KERN_SUCCESS ? 0 : EIO;
	}
	if (error == 0) {
		error = read_pages(node, (uint64_t)ap->a_f_offset, (char *)pages + ap->a_pl_offset, valid);
		ubc_upl_unmap(ap->a_pl);
	}
	if (ap->a_flags & UPL_NOCOMMIT) {
		return error;
	}
	if (error) {
		ubc_upl_abort_range(ap->a_pl, ap->a_pl_offset, size, UPL_ABORT_FREE_ON_EMPTY | UPL_ABORT_ERROR);
		return error;
	}
	ubc_upl_commit_range(ap->a_pl, ap->a_pl_offset, valid,
	    UPL_COMMIT_FREE_ON_EMPTY | UPL_COMMIT_CLEAR_DIRTY | UPL_COMMIT_WRITTEN_BY_KERNEL);
	if (valid < size) {
		ubc_upl_abort_range(ap->a_pl, ap->a_pl_offset + valid, size - valid,
		    UPL_ABORT_FREE_ON_EMPTY | UPL_ABORT_ERROR);
	}
	return 0;
}

/* The node lock is not taken because pages are also written while it is held. */
static int
op_pageout(struct vnop_pageout_args *ap)
{
	struct node *node = vnode_fsnode(ap->a_vp);
	struct volume *volume = node->volume;
	upl_size_t size = (upl_size_t)ap->a_size;
	vm_offset_t pages = 0;
	int error = 0;

	if (ap->a_pl == NULL || ap->a_f_offset < 0) {
		return EINVAL;
	}
	/* Writing back needs new memory, which may be what the holder of the lock is waiting for. */
	if (ap->a_flags & (UPL_IOSYNC | UPL_MSYNC)) {
		lck_mtx_lock(volume->lock);
	} else if (!lck_mtx_try_lock(volume->lock)) {
		error = EAGAIN;
	}
	if (error == 0) {
		uint64_t offset = (uint64_t)ap->a_f_offset;
		if (!node->gone && offset < node->attributes.size) {
			size_t len = (size_t)MIN((uint64_t)size, node->attributes.size - offset);
			error = ubc_upl_map(ap->a_pl, &pages) == KERN_SUCCESS ? 0 : EIO;
			if (error == 0) {
				error = tmpfs_write(volume->fs, node->attributes.id, offset,
				    (const char *)pages + ap->a_pl_offset, len, now());
				ubc_upl_unmap(ap->a_pl);
				refresh(node);
			}
		}
		lck_mtx_unlock(volume->lock);
	}
	if (ap->a_flags & UPL_NOCOMMIT) {
		return error;
	}
	if (error) {
		ubc_upl_abort_range(ap->a_pl, ap->a_pl_offset, size, UPL_ABORT_FREE_ON_EMPTY);
	} else {
		ubc_upl_commit_range(ap->a_pl, ap->a_pl_offset, size,
		    UPL_COMMIT_FREE_ON_EMPTY | UPL_COMMIT_CLEAR_DIRTY);
	}
	return error;
}

static void
push_pages(vnode_t vp, uint64_t start, uint64_t end)
{
	if (ubc_pages_resident(vp)) {
		ubc_msync(vp, (off_t)trunc_page_64(start), (off_t)round_page_64(end), NULL, UBC_PUSHDIRTY | UBC_SYNC);
	}
}

static void
drop_pages(vnode_t vp, uint64_t start, uint64_t end)
{
	if (ubc_pages_resident(vp)) {
		ubc_msync(vp, (off_t)trunc_page_64(start), (off_t)round_page_64(end), NULL, UBC_INVALIDATE);
	}
}

/* The node lock is held. */
static int
write_file(vnode_t vp, uint64_t offset, const void *data, size_t len)
{
	struct node *node = vnode_fsnode(vp);
	struct volume *volume = node->volume;
	uint64_t old = node->attributes.size;
	uint64_t start = MIN(offset, old);

	push_pages(vp, start, offset + len);
	struct tmpfs *fs = enter(volume);
	int error = tmpfs_write(fs, node->attributes.id, offset, data, len, now());
	if (error == 0) {
		error = refresh(node);
	}
	leave(volume, 0);
	if (node->attributes.size != old) {
		ubc_setsize(vp, (off_t)node->attributes.size);
	}
	drop_pages(vp, start, offset + len);
	return error;
}

/* The node lock is held. */
static int
resize_file(vnode_t vp, uint64_t size)
{
	struct node *node = vnode_fsnode(vp);
	struct volume *volume = node->volume;
	uint64_t edge = MIN(size, node->attributes.size);

	push_pages(vp, edge, edge + 1);
	struct tmpfs *fs = enter(volume);
	int error = tmpfs_resize(fs, node->attributes.id, size, now());
	if (error == 0) {
		error = refresh(node);
	}
	leave(volume, 0);
	if (error == 0) {
		ubc_setsize(vp, (off_t)size);
		drop_pages(vp, edge, edge + 1);
	}
	return error;
}

static int
change_attributes(struct node *node, const struct tmpfs_changes *changes)
{
	struct tmpfs *fs = enter(node->volume);
	int error = tmpfs_set_attributes(fs, node->attributes.id, changes, now());
	return leave(node->volume, error ? error : refresh(node));
}

static int
op_write(struct vnop_write_args *ap)
{
	vnode_t vp = ap->a_vp;
	struct node *node = vnode_fsnode(vp);
	uio_t uio = ap->a_uio;
	int error = 0;

	if (!vnode_isreg(vp)) {
		return vnode_isdir(vp) ? EISDIR : EPERM;
	}
	if (uio_offset(uio) < 0) {
		return EINVAL;
	}
	if (uio_resid(uio) == 0) {
		return 0;
	}
	size_t size = (size_t)MIN(uio_resid(uio), WRITE_SIZE);
	char *bounce = IOMalloc(size);
	if (bounce == NULL) {
		return ENOMEM;
	}
	while (error == 0 && uio_resid(uio) > 0) {
		user_ssize_t left = uio_resid(uio);
		off_t offset = uio_offset(uio);
		size_t step = (size_t)MIN((uint64_t)left, size - (uint64_t)offset % MIN(size, PAGE_SIZE));
		/* A page fault here may need the volume, so no lock is held. */
		error = uiomove(bounce, (int)step, uio);
		if (error) {
			break;
		}
		lck_rw_lock_exclusive(node->lock);
		if (ap->a_ioflag & IO_APPEND) {
			offset = (off_t)node->attributes.size;
		}
		error = write_file(vp, (uint64_t)offset, bounce, step);
		lck_rw_unlock_exclusive(node->lock);
		if (error) {
			uio_setresid(uio, left);
			uio_setoffset(uio, offset);
		} else {
			uio_setoffset(uio, offset + (off_t)step);
		}
	}
	IOFree(bounce, size);
	if (error == 0 && (node->attributes.mode & (S_ISUID | S_ISGID)) && !vfs_context_issuser(ap->a_context)) {
		struct tmpfs_changes changes = {
			.mode = node->attributes.mode & ~(S_ISUID | S_ISGID),
			.set = TMPFS_SET_MODE,
		};
		error = change_attributes(node, &changes);
	}
	return error;
}

static int
set_attributes(vnode_t vp, struct vnode_attr *va)
{
	struct node *node = vnode_fsnode(vp);
	struct tmpfs_changes changes = { 0 };
	int error = 0;

	if (VATTR_IS_ACTIVE(va, va_data_size)) {
		if (vnode_isreg(vp)) {
			lck_rw_lock_exclusive(node->lock);
			if (va->va_data_size != node->attributes.size) {
				error = resize_file(vp, va->va_data_size);
			}
			lck_rw_unlock_exclusive(node->lock);
			if (error) {
				return error;
			}
		}
		VATTR_SET_SUPPORTED(va, va_data_size);
	}
#define CHANGE(field, bit, to, value) \
	if (VATTR_IS_ACTIVE(va, field)) { \
	        changes.to = value; \
	        changes.set |= bit; \
	        VATTR_SET_SUPPORTED(va, field); \
	}
	CHANGE(va_mode, TMPFS_SET_MODE, mode, va->va_mode & ALLPERMS)
	CHANGE(va_uid, TMPFS_SET_UID, uid, va->va_uid)
	CHANGE(va_gid, TMPFS_SET_GID, gid, va->va_gid)
	CHANGE(va_flags, TMPFS_SET_FLAGS, flags, va->va_flags)
	CHANGE(va_create_time, TMPFS_SET_CREATED, created, from_time(&va->va_create_time))
	CHANGE(va_modify_time, TMPFS_SET_MODIFIED, modified, from_time(&va->va_modify_time))
	CHANGE(va_access_time, TMPFS_SET_ACCESSED, accessed, from_time(&va->va_access_time))
#undef CHANGE
	return changes.set != 0 ? change_attributes(node, &changes) : 0;
}

static int
op_setattr(struct vnop_setattr_args *ap)
{
	return set_attributes(ap->a_vp, ap->a_vap);
}

static int
create_node(vnode_t dvp, vnode_t *out, struct componentname *name, struct vnode_attr *va, uint16_t type,
    const char *link)
{
	struct node *dir = vnode_fsnode(dvp);
	struct volume *volume = dir->volume;
	struct tmpfs_name place = name_in(dvp, name);
	uint64_t id;

	struct tmpfs_changes file = {
		.mode = type | (VATTR_IS_ACTIVE(va, va_mode) ? va->va_mode & ALLPERMS : 0),
		.uid = VATTR_IS_ACTIVE(va, va_uid) ? va->va_uid : 0,
		.gid = VATTR_IS_ACTIVE(va, va_gid) ? va->va_gid : dir->attributes.gid,
	};
	struct tmpfs *fs = enter(volume);
	int error = tmpfs_create(fs, &place, &file, link, now(), &id);
	if (error == 0) {
		error = refresh(dir);
	}
	leave(volume, 0);
	if (error) {
		return error;
	}
	cache_purge_negatives(dvp);
	error = get_vnode(volume, vnode_mount(dvp), id, dvp, name, out);
	if (error) {
		return error;
	}
	VATTR_CLEAR_ACTIVE(va, va_mode);
	VATTR_CLEAR_ACTIVE(va, va_uid);
	VATTR_CLEAR_ACTIVE(va, va_gid);
	error = set_attributes(*out, va);
	VATTR_SET_ACTIVE(va, va_mode);
	VATTR_SET_ACTIVE(va, va_uid);
	VATTR_SET_ACTIVE(va, va_gid);
	VATTR_SET_SUPPORTED(va, va_mode);
	VATTR_SET_SUPPORTED(va, va_uid);
	VATTR_SET_SUPPORTED(va, va_gid);
	VATTR_SET_SUPPORTED(va, va_type);
	if (error) {
		vnode_put(*out);
		*out = NULLVP;
	}
	return error;
}

static int
op_create(struct vnop_create_args *ap)
{
	uint16_t type = S_IFREG;
	if (VATTR_IS_ACTIVE(ap->a_vap, va_type) && ap->a_vap->va_type != VREG) {
		if (ap->a_vap->va_type != VSOCK) {
			return ENOTSUP;
		}
		type = S_IFSOCK;
	}
	return create_node(ap->a_dvp, ap->a_vpp, ap->a_cnp, ap->a_vap, type, NULL);
}

static int
op_mknod(struct vnop_mknod_args *ap)
{
	uint16_t type;
	switch (ap->a_vap->va_type) {
	case VREG:
		type = S_IFREG;
		break;
	case VFIFO:
		type = S_IFIFO;
		break;
	case VSOCK:
		type = S_IFSOCK;
		break;
	default:
		return ENOTSUP;
	}
	return create_node(ap->a_dvp, ap->a_vpp, ap->a_cnp, ap->a_vap, type, NULL);
}

static int
op_mkdir(struct vnop_mkdir_args *ap)
{
	return create_node(ap->a_dvp, ap->a_vpp, ap->a_cnp, ap->a_vap, S_IFDIR, NULL);
}

static int
op_symlink(struct vnop_symlink_args *ap)
{
	return create_node(ap->a_dvp, ap->a_vpp, ap->a_cnp, ap->a_vap, S_IFLNK, ap->a_target);
}

/* After a name of the file was removed. The container is locked. */
static void
note_removed(struct node *node)
{
	if (refresh(node) == 0 && !S_ISDIR(node->attributes.mode) && node->attributes.links == 0) {
		node->orphan = true;
	}
}

static int
remove_name(vnode_t dvp, vnode_t vp, struct componentname *name)
{
	struct node *dir = vnode_fsnode(dvp);
	struct node *node = vnode_fsnode(vp);
	struct volume *volume = dir->volume;
	struct tmpfs_name place = name_in(dvp, name);

	struct tmpfs *fs = enter(volume);
	int error = tmpfs_remove(fs, &place, now());
	if (error == 0) {
		note_removed(node);
		error = refresh(dir);
	}
	leave(volume, 0);
	if (error == 0) {
		cache_purge(vp);
		if (node->orphan || vnode_isdir(vp)) {
			vnode_recycle(vp);
		}
	}
	return error;
}

static int
op_remove(struct vnop_remove_args *ap)
{
	if (vnode_isdir(ap->a_vp)) {
		return EPERM;
	}
	if ((ap->a_flags & VNODE_REMOVE_NODELETEBUSY) && vnode_isinuse(ap->a_vp, 0)) {
		return EBUSY;
	}
	return remove_name(ap->a_dvp, ap->a_vp, ap->a_cnp);
}

static int
op_rmdir(struct vnop_rmdir_args *ap)
{
	return remove_name(ap->a_dvp, ap->a_vp, ap->a_cnp);
}

static int
op_link(struct vnop_link_args *ap)
{
	struct node *node = vnode_fsnode(ap->a_vp);
	struct node *dir = vnode_fsnode(ap->a_tdvp);
	struct volume *volume = node->volume;
	struct tmpfs_name place = name_in(ap->a_tdvp, ap->a_cnp);

	struct tmpfs *fs = enter(volume);
	int error = tmpfs_link(fs, node->attributes.id, &place, now());
	if (error == 0) {
		error = refresh(node);
	}
	if (error == 0) {
		error = refresh(dir);
	}
	leave(volume, 0);
	cache_purge_negatives(ap->a_tdvp);
	return error;
}

static int
op_rename(struct vnop_rename_args *ap)
{
	struct node *from = vnode_fsnode(ap->a_fdvp);
	struct node *to = vnode_fsnode(ap->a_tdvp);
	struct node *node = vnode_fsnode(ap->a_fvp);
	struct volume *volume = from->volume;
	struct tmpfs_name source = name_in(ap->a_fdvp, ap->a_fcnp);
	struct tmpfs_name target = name_in(ap->a_tdvp, ap->a_tcnp);
	bool replaced = ap->a_tvp != NULLVP && ap->a_tvp != ap->a_fvp;

	struct tmpfs *fs = enter(volume);
	int error = tmpfs_rename(fs, &source, &target, now());
	if (error == 0) {
		if (replaced) {
			note_removed(vnode_fsnode(ap->a_tvp));
		}
		error = refresh(node);
		if (error == 0) {
			error = refresh(from);
		}
		if (error == 0 && to != from) {
			error = refresh(to);
		}
	}
	leave(volume, 0);
	if (error) {
		return error;
	}
	cache_purge(ap->a_fvp);
	cache_purge_negatives(ap->a_tdvp);
	if (replaced) {
		struct node *old = vnode_fsnode(ap->a_tvp);
		cache_purge(ap->a_tvp);
		if (old->orphan || vnode_isdir(ap->a_tvp)) {
			vnode_recycle(ap->a_tvp);
		}
	}
	if (ap->a_tvp == ap->a_fvp && node->attributes.links > 1 && !vnode_isdir(ap->a_fvp)) {
		/* Another name of the same file, both stay. */
		return 0;
	}
	vnode_update_identity(ap->a_fvp, ap->a_tdvp, ap->a_tcnp->cn_nameptr, ap->a_tcnp->cn_namelen, 0,
	    VNODE_UPDATE_NAME | VNODE_UPDATE_PARENT | VNODE_UPDATE_CACHE);
	return 0;
}

/* Changed pages have to reach the file before the vnode goes. */
static int
op_fsync(struct vnop_fsync_args *ap)
{
	struct node *node = vnode_fsnode(ap->a_vp);
	if (vnode_isreg(ap->a_vp)) {
		push_pages(ap->a_vp, 0, node->attributes.size);
	}
	return 0;
}

static void
finish_orphan(struct node *node)
{
	if (node->orphan) {
		struct tmpfs *fs = enter(node->volume);
		node->orphan = false;
		node->gone = true;
		leave(node->volume, tmpfs_reclaim(fs, node->attributes.id));
	}
}

static int
op_inactive(struct vnop_inactive_args *ap)
{
	struct node *node = vnode_fsnode(ap->a_vp);
	if (node->orphan) {
		if (vnode_isreg(ap->a_vp)) {
			ubc_setsize(ap->a_vp, 0);
		}
		finish_orphan(node);
		vnode_recycle(ap->a_vp);
	}
	return 0;
}

struct listing {
	char *data;
	size_t size;
	size_t used;
	uint64_t position;
	int count;
	bool extended;
	bool full;
};

static bool
emit_entry(void *context, const char *name, size_t len, uint64_t id, uint8_t kind, uint64_t next)
{
	struct listing *listing = context;
	void *at = listing->data + listing->used;
	size_t size;

	next += DOT_ENTRIES;
	if (listing->extended) {
		struct direntry *entry = at;
		len = MIN(len, sizeof(entry->d_name) - 1);
		size = roundup(offsetof(struct direntry, d_name) + len + 1, 8);
		if (size > listing->size - listing->used) {
			listing->full = true;
			return false;
		}
		bzero(entry, size);
		entry->d_ino = id;
		entry->d_seekoff = next;
		entry->d_reclen = (uint16_t)size;
		entry->d_namlen = (uint16_t)len;
		entry->d_type = kind;
		memcpy(entry->d_name, name, len);
	} else {
		struct dirent *entry = at;
		len = MIN(len, sizeof(entry->d_name) - 1);
		size = roundup(offsetof(struct dirent, d_name) + len + 1, 4);
		if (size > listing->size - listing->used) {
			listing->full = true;
			return false;
		}
		bzero(entry, size);
		entry->d_ino = (ino_t)id;
		entry->d_reclen = (uint16_t)size;
		entry->d_namlen = (uint8_t)len;
		entry->d_type = kind;
		memcpy(entry->d_name, name, len);
	}
	listing->used += size;
	listing->position = next;
	listing->count++;
	return true;
}

/* Filled first and copied later, because copying may need a page from this volume. */
static int
start_listing(struct listing *listing, struct vnop_readdir_args *ap, uint64_t id, uint64_t parent)
{
	*listing = (struct listing){
		.position = (uint64_t)uio_offset(ap->a_uio),
		.extended = (ap->a_flags & VNODE_READDIR_EXTENDED) != 0,
	};
	if (uio_offset(ap->a_uio) < 0 || uio_resid(ap->a_uio) <= 0) {
		return EINVAL;
	}
	listing->size = (size_t)MIN(uio_resid(ap->a_uio), LIST_SIZE);
	listing->data = IOMalloc(listing->size);
	if (listing->data == NULL) {
		return ENOMEM;
	}
	bool more = true;
	if (listing->position == 0) {
		more = emit_entry(listing, ".", 1, id, DT_DIR, 1 - DOT_ENTRIES);
	}
	if (more && listing->position == 1) {
		emit_entry(listing, "..", 2, parent, DT_DIR, 0);
	}
	return 0;
}

static int
finish_listing(struct listing *listing, struct vnop_readdir_args *ap, int error)
{
	if (error == 0 && listing->full && listing->count == 0) {
		error = EINVAL;
	}
	if (error == 0 && listing->used > 0) {
		error = uiomove(listing->data, (int)listing->used, ap->a_uio);
	}
	if (listing->data != NULL) {
		IOFree(listing->data, listing->size);
	}
	if (error) {
		return error;
	}
	uio_setoffset(ap->a_uio, (off_t)listing->position);
	if (ap->a_eofflag != NULL) {
		*ap->a_eofflag = !listing->full;
	}
	if (ap->a_numdirent != NULL) {
		*ap->a_numdirent = listing->count;
	}
	return 0;
}

static int
op_readdir(struct vnop_readdir_args *ap)
{
	struct node *node = vnode_fsnode(ap->a_vp);
	struct listing listing;

	if (!vnode_isdir(ap->a_vp)) {
		return ENOTDIR;
	}
	int error = start_listing(&listing, ap, node->attributes.id, node->attributes.parent);
	if (error == 0 && !listing.full) {
		struct tmpfs *fs = enter(node->volume);
		error = leave(node->volume, tmpfs_read_dir(fs, node->attributes.id, listing.position - DOT_ENTRIES,
		    emit_entry, &listing));
	}
	return finish_listing(&listing, ap, error);
}

struct transfer {
	char *data;
	size_t size;
	int error;
};

/* Adds to a buffer that is copied out after the volume is unlocked. */
static bool
collect(struct transfer *transfer, const char *data, size_t len, size_t more)
{
	size_t size = transfer->size + len + more;
	char *grown = size > MAX_XATTR ? NULL : IOMalloc(size);
	if (grown == NULL) {
		transfer->error = ENOMEM;
		return false;
	}
	if (transfer->data != NULL) {
		memcpy(grown, transfer->data, transfer->size);
		IOFree(transfer->data, transfer->size);
	}
	memcpy(grown + transfer->size, data, len);
	bzero(grown + transfer->size + len, more);
	transfer->data = grown;
	transfer->size = size;
	return true;
}

static bool
emit_data(void *context, const char *data, size_t len)
{
	return len == 0 || collect(context, data, len, 0);
}

static bool
emit_name(void *context, const char *name, size_t len)
{
	return collect(context, name, len, 1);
}

static int
read_xattr(struct node *node, const char *name, struct transfer *transfer)
{
	struct tmpfs *fs = enter(node->volume);
	return leave(node->volume, tmpfs_xattr(fs, node->attributes.id, name, emit_data, transfer));
}

static int
send(struct transfer *transfer, uio_t uio, size_t *size, bool whole, int error)
{
	if (error == 0) {
		error = transfer->error;
	}
	if (error == 0 && size != NULL) {
		*size = transfer->size;
	}
	if (error == 0 && uio != NULL && (size_t)uio_offset(uio) < transfer->size) {
		size_t offset = (size_t)uio_offset(uio);
		size_t left = transfer->size - offset;
		if (whole && offset == 0 && (user_ssize_t)left > uio_resid(uio)) {
			error = ERANGE;
		} else {
			error = uiomove(transfer->data + offset, (int)MIN((user_ssize_t)left, uio_resid(uio)), uio);
		}
	}
	if (transfer->data != NULL) {
		IOFree(transfer->data, transfer->size);
	}
	return error;
}

static int
op_readlink(struct vnop_readlink_args *ap)
{
	struct node *node = vnode_fsnode(ap->a_vp);
	struct transfer transfer = { 0 };

	if (!vnode_islnk(ap->a_vp)) {
		return EINVAL;
	}
	struct tmpfs *fs = enter(node->volume);
	int error = leave(node->volume, tmpfs_read_link(fs, node->attributes.id, emit_data, &transfer));
	return send(&transfer, ap->a_uio, NULL, false, error);
}

static int
op_getxattr(struct vnop_getxattr_args *ap)
{
	struct transfer transfer = { 0 };
	int error = read_xattr(vnode_fsnode(ap->a_vp), ap->a_name, &transfer);
	return send(&transfer, ap->a_uio, ap->a_size, true, error);
}

static int
op_listxattr(struct vnop_listxattr_args *ap)
{
	struct node *node = vnode_fsnode(ap->a_vp);
	struct transfer transfer = { 0 };
	struct tmpfs *fs = enter(node->volume);
	int error = leave(node->volume, tmpfs_xattrs(fs, node->attributes.id, emit_name, &transfer));
	return send(&transfer, ap->a_uio, ap->a_size, true, error);
}

static int
op_setxattr(struct vnop_setxattr_args *ap)
{
	struct node *node = vnode_fsnode(ap->a_vp);
	struct transfer old = { 0 };
	size_t offset = (size_t)uio_offset(ap->a_uio);
	size_t len = (size_t)uio_resid(ap->a_uio);

	if (offset > MAX_XATTR || len > MAX_XATTR - offset) {
		return E2BIG;
	}
	int error = read_xattr(node, ap->a_name, &old);
	if (error == 0) {
		error = old.error;
	}
	if (error == 0 && (ap->a_options & XATTR_CREATE)) {
		error = EEXIST;
	}
	if (error == ENOATTR && !(ap->a_options & XATTR_REPLACE)) {
		error = 0;
	}
	size_t kept = offset == 0 ? 0 : old.size;
	size_t size = MAX(offset + len, kept);
	char *data = error ? NULL : IOMalloc(size + 1);
	if (error == 0 && data == NULL) {
		error = ENOMEM;
	}
	if (error == 0) {
		bzero(data, size + 1);
		if (kept > 0) {
			memcpy(data, old.data, kept);
		}
		error = len == 0 ? 0 : uiomove(data + offset, (int)len, ap->a_uio);
	}
	if (error == 0) {
		struct tmpfs *fs = enter(node->volume);
		error = tmpfs_set_xattr(fs, node->attributes.id, ap->a_name, data, size, now());
		leave(node->volume, error ? error : refresh(node));
	}
	if (data != NULL) {
		IOFree(data, size + 1);
	}
	if (old.data != NULL) {
		IOFree(old.data, old.size);
	}
	return error;
}

static int
op_removexattr(struct vnop_removexattr_args *ap)
{
	struct node *node = vnode_fsnode(ap->a_vp);
	struct tmpfs *fs = enter(node->volume);
	int error = tmpfs_remove_xattr(fs, node->attributes.id, ap->a_name, now());
	return leave(node->volume, error ? error : refresh(node));
}

static int
op_pathconf(struct vnop_pathconf_args *ap)
{
	switch (ap->a_name) {
	case _PC_LINK_MAX:
		*ap->a_retval = INT_MAX;
		return 0;
	case _PC_NAME_MAX:
		*ap->a_retval = NAME_MAX;
		return 0;
	case _PC_PATH_MAX:
		*ap->a_retval = PATH_MAX;
		return 0;
	case _PC_PIPE_BUF:
		*ap->a_retval = PIPE_BUF;
		return 0;
	case _PC_CHOWN_RESTRICTED:
	case _PC_NO_TRUNC:
		*ap->a_retval = 200112;
		return 0;
	case _PC_CASE_SENSITIVE:
		*ap->a_retval = !((struct node *)vnode_fsnode(ap->a_vp))->volume->ignore_case;
		return 0;
	case _PC_CASE_PRESERVING:
		*ap->a_retval = 1;
		return 0;
	case _PC_FILESIZEBITS:
		*ap->a_retval = 64;
		return 0;
	case _PC_XATTR_SIZE_BITS:
		*ap->a_retval = 31;
		return 0;
	default:
		return EINVAL;
	}
}

static int
op_reclaim(struct vnop_reclaim_args *ap)
{
	struct node *node = vnode_fsnode(ap->a_vp);
	struct volume *volume = node->volume;

	finish_orphan(node);
	lck_mtx_lock(volume->nodes_lock);
	unlink_node(node);
	lck_mtx_unlock(volume->nodes_lock);
	vnode_removefsref(ap->a_vp);
	vnode_clearfsnode(ap->a_vp);
	free_node(node);
	return 0;
}

#define OP(name, function) { &name, (int (*)(void *))function }
#define SHARED_OPS \
	{ &vnop_default_desc, (int (*)(void *))(void (*)(void))vn_default_error }, \
	OP(vnop_getattr_desc, op_getattr), \
	OP(vnop_setattr_desc, op_setattr), \
	OP(vnop_remove_desc, op_remove), \
	OP(vnop_link_desc, op_link), \
	OP(vnop_rename_desc, op_rename), \
	OP(vnop_fsync_desc, op_fsync), \
	OP(vnop_reclaim_desc, op_reclaim), \
	OP(vnop_pathconf_desc, op_pathconf), \
	OP(vnop_getxattr_desc, op_getxattr), \
	OP(vnop_listxattr_desc, op_listxattr), \
	OP(vnop_setxattr_desc, op_setxattr), \
	OP(vnop_removexattr_desc, op_removexattr)

static const struct vnodeopv_entry_desc vnode_entries[] = {
	SHARED_OPS,
	OP(vnop_lookup_desc, op_lookup),
	OP(vnop_open_desc, op_success),
	OP(vnop_close_desc, op_success),
	OP(vnop_create_desc, op_create),
	OP(vnop_mknod_desc, op_mknod),
	OP(vnop_mkdir_desc, op_mkdir),
	OP(vnop_symlink_desc, op_symlink),
	OP(vnop_rmdir_desc, op_rmdir),
	OP(vnop_read_desc, op_read),
	OP(vnop_write_desc, op_write),
	OP(vnop_mmap_desc, op_success),
	OP(vnop_mnomap_desc, op_success),
	OP(vnop_readdir_desc, op_readdir),
	OP(vnop_readlink_desc, op_readlink),
	OP(vnop_inactive_desc, op_inactive),
	OP(vnop_pagein_desc, op_pagein),
	OP(vnop_pageout_desc, op_pageout),
	{ NULL, NULL },
};

static const struct vnodeopv_entry_desc fifo_entries[] = {
	SHARED_OPS,
	OP(vnop_open_desc, fifo_open),
	OP(vnop_close_desc, fifo_close),
	OP(vnop_read_desc, fifo_read),
	OP(vnop_write_desc, fifo_write),
	OP(vnop_ioctl_desc, fifo_ioctl),
	OP(vnop_select_desc, fifo_select),
	OP(vnop_inactive_desc, op_inactive),
	{ NULL, NULL },
};

static const struct vnodeopv_desc vnode_table = { &vnode_ops, vnode_entries };
static const struct vnodeopv_desc fifo_table = { &fifo_ops, fifo_entries };

static void
delete_volume(struct volume *volume)
{
	tmpfs_delete(volume->fs);
	lck_mtx_free(volume->lock, lock_group);
	lck_mtx_free(volume->nodes_lock, lock_group);
	IOFree(volume, sizeof(*volume));
}

/* Every page of this file system stays in memory. */
static uint64_t
most_pages(void)
{
	uint64_t memory = 0;
	size_t len = sizeof(memory);
	sysctlbyname("hw.memsize", &memory, &len, NULL, 0);
	return memory / 2 / PAGE_SIZE;
}

static int
fs_mount(mount_t mp, __unused vnode_t device, user_addr_t data, vfs_context_t context)
{
	struct mount_arguments args;
	int error = copyin(data, &args, sizeof(args));
	if (error) {
		return error;
	}
	struct tmpfs_options options = {
		.pages = MIN(args.pages, most_pages()),
		.nodes = args.nodes,
		.ignore_case = args.ignore_case != 0,
	};
	if (vfs_isupdate(mp)) {
		struct volume *mounted = vfs_fsprivate(mp);
		return leave(mounted, tmpfs_set_limit(enter(mounted), options.pages));
	}
	struct volume *volume = IOMalloc(sizeof(*volume));
	if (volume == NULL) {
		return ENOMEM;
	}
	bzero(volume, sizeof(*volume));
	struct tmpfs_changes root = {
		.mode = S_IFDIR | 0755,
		.uid = kauth_cred_getuid(vfs_context_ucred(context)),
		.gid = kauth_cred_getgid(vfs_context_ucred(context)),
	};
	volume->lock = lck_mtx_alloc_init(lock_group, LCK_ATTR_NULL);
	volume->nodes_lock = lck_mtx_alloc_init(lock_group, LCK_ATTR_NULL);
	volume->ignore_case = options.ignore_case;
	volume->fs = tmpfs_new(&options, &root, now());

	vfs_getnewfsid(mp);
	struct vfsstatfs *stat = vfs_statfs(mp);
	volume->fsid = (uint32_t)stat->f_fsid.val[0];
	strlcpy(stat->f_mntfromname, "tmpfs", sizeof(stat->f_mntfromname));
	vfs_setfsprivate(mp, volume);
	vfs_setflags(mp, MNT_LOCAL);
	vfs_setlocklocal(mp);
	return 0;
}

static int
fs_start(__unused mount_t mp, __unused int flags, __unused vfs_context_t context)
{
	return 0;
}

static int
fs_unmount(mount_t mp, int flags, __unused vfs_context_t context)
{
	int error = vflush(mp, NULLVP, (flags & MNT_FORCE) ? FORCECLOSE : 0);
	if (error == 0) {
		struct volume *volume = vfs_fsprivate(mp);
		vfs_setfsprivate(mp, NULL);
		delete_volume(volume);
	}
	return error;
}

static int
fs_vget(mount_t mp, ino64_t id, vnode_t *out, __unused vfs_context_t context)
{
	return get_vnode(vfs_fsprivate(mp), mp, id, NULLVP, NULL, out);
}

static int
fs_root(mount_t mp, vnode_t *out, vfs_context_t context)
{
	return fs_vget(mp, ROOT_ID, out, context);
}

static int
fs_getattr(mount_t mp, struct vfs_attr *fa, __unused vfs_context_t context)
{
	struct volume *volume = vfs_fsprivate(mp);
	struct tmpfs_usage usage;

	tmpfs_usage(enter(volume), &usage);
	leave(volume, 0);
	uint64_t left = usage.limit - usage.used;
	VFSATTR_RETURN(fa, f_objcount, usage.count);
	VFSATTR_RETURN(fa, f_bsize, PAGE_SIZE);
	VFSATTR_RETURN(fa, f_iosize, CHUNK_SIZE);
	VFSATTR_RETURN(fa, f_blocks, usage.limit);
	VFSATTR_RETURN(fa, f_bfree, left);
	VFSATTR_RETURN(fa, f_bavail, left);
	VFSATTR_RETURN(fa, f_bused, usage.used);
	VFSATTR_RETURN(fa, f_maxobjcount, usage.most);
	VFSATTR_RETURN(fa, f_files, usage.most);
	VFSATTR_RETURN(fa, f_ffree, usage.most - usage.count);
	if (VFSATTR_IS_ACTIVE(fa, f_capabilities)) {
		uint32_t format = VOL_CAP_FMT_SYMBOLICLINKS | VOL_CAP_FMT_HARDLINKS | VOL_CAP_FMT_SPARSE_FILES |
		    VOL_CAP_FMT_CASE_PRESERVING | VOL_CAP_FMT_FAST_STATFS |
		    VOL_CAP_FMT_2TB_FILESIZE | VOL_CAP_FMT_HIDDEN_FILES | VOL_CAP_FMT_64BIT_OBJECT_IDS;
		if (!volume->ignore_case) {
			format |= VOL_CAP_FMT_CASE_SENSITIVE;
		}
		bzero(&fa->f_capabilities, sizeof(fa->f_capabilities));
		fa->f_capabilities.capabilities[VOL_CAPABILITIES_FORMAT] = format;
		fa->f_capabilities.valid[VOL_CAPABILITIES_FORMAT] = format | VOL_CAP_FMT_CASE_SENSITIVE;
		fa->f_capabilities.capabilities[VOL_CAPABILITIES_INTERFACES] = VOL_CAP_INT_EXTENDED_ATTR;
		fa->f_capabilities.valid[VOL_CAPABILITIES_INTERFACES] = VOL_CAP_INT_EXTENDED_ATTR;
		VFSATTR_SET_SUPPORTED(fa, f_capabilities);
	}
	if (VFSATTR_IS_ACTIVE(fa, f_vol_name)) {
		strlcpy(fa->f_vol_name, "tmpfs", MAXPATHLEN);
		VFSATTR_SET_SUPPORTED(fa, f_vol_name);
	}
	return 0;
}

static int
fs_sync(__unused mount_t mp, __unused int wait, __unused vfs_context_t context)
{
	return 0;
}

static int
fs_init(__unused struct vfsconf *config)
{
	return 0;
}

static struct vfsops fs_ops = {
	.vfs_mount = fs_mount,
	.vfs_start = fs_start,
	.vfs_unmount = fs_unmount,
	.vfs_root = fs_root,
	.vfs_getattr = fs_getattr,
	.vfs_sync = fs_sync,
	.vfs_vget = fs_vget,
	.vfs_init = fs_init,
};

int
tmpfs_register(void)
{
	const struct vnodeopv_desc *tables[] = { &vnode_table, &fifo_table };
	struct vfs_fsentry entry = {
		.vfe_vfsops = &fs_ops,
		.vfe_vopcnt = 2,
		.vfe_opvdescs = (struct vnodeopv_desc **)tables,
		.vfe_fsname = "tmpfs",
		.vfe_flags = VFS_TBLTHREADSAFE | VFS_TBLFSNODELOCK | VFS_TBLNOTYPENUM | VFS_TBL64BITREADY |
		    VFS_TBLNATIVEXATTR | VFS_TBLREADDIR_EXTENDED,
	};
	return registration != NULL ? 0 : vfs_fsadd(&entry, &registration);
}

static kern_return_t
module_start(__unused kmod_info_t *info, __unused void *data)
{
	lock_group = lck_grp_alloc_init("tmpfs", LCK_GRP_ATTR_NULL);
	return KERN_SUCCESS;
}

static kern_return_t
module_stop(__unused kmod_info_t *info, __unused void *data)
{
	if (registration != NULL && vfs_fsremove(registration) != 0) {
		return KERN_FAILURE;
	}
	lck_grp_free(lock_group);
	return KERN_SUCCESS;
}

__attribute__((visibility("default"))) KMOD_EXPLICIT_DECL(org.openxnu.filesystems.tmpfs, "0.1.0", module_start, module_stop)
