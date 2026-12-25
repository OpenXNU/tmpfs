#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct tmpfs;

struct tmpfs_attributes {
	uint64_t id;
	uint64_t parent;
	uint64_t size;
	uint64_t allocated;
	uint64_t created;
	uint64_t modified;
	uint64_t changed;
	uint64_t accessed;
	uint32_t links;
	uint32_t uid;
	uint32_t gid;
	uint32_t flags;
	uint32_t device;
	uint16_t mode;
};

enum {
	TMPFS_SET_MODE = 1,
	TMPFS_SET_UID = 2,
	TMPFS_SET_GID = 4,
	TMPFS_SET_FLAGS = 8,
	TMPFS_SET_CREATED = 16,
	TMPFS_SET_MODIFIED = 32,
	TMPFS_SET_ACCESSED = 64,
};

/* `set` says which values count. */
struct tmpfs_changes {
	uint64_t created;
	uint64_t modified;
	uint64_t accessed;
	uint32_t set;
	uint32_t uid;
	uint32_t gid;
	uint32_t flags;
	uint16_t mode;
};

struct tmpfs_name {
	uint64_t directory;
	const char *text;
	size_t len;
};

struct tmpfs_usage {
	uint64_t limit;
	uint64_t used;
	uint64_t count;
	uint64_t most;
};

struct tmpfs_options {
	uint64_t pages;
	uint64_t nodes;
	bool ignore_case;
};

typedef bool tmpfs_entry_fn(void *context, const char *name, size_t len, uint64_t id, uint8_t kind, uint64_t next);
typedef bool tmpfs_data_fn(void *context, const char *data, size_t len);

/* All functions return an errno. The caller makes sure that only one runs at a time. */
struct tmpfs *tmpfs_new(const struct tmpfs_options *options, const struct tmpfs_changes *root, uint64_t now);
void tmpfs_delete(struct tmpfs *fs);
void tmpfs_usage(const struct tmpfs *fs, struct tmpfs_usage *usage);
int tmpfs_set_limit(struct tmpfs *fs, uint64_t limit);
int tmpfs_attributes(const struct tmpfs *fs, uint64_t id, struct tmpfs_attributes *attributes);
int tmpfs_set_attributes(struct tmpfs *fs, uint64_t id, const struct tmpfs_changes *changes, uint64_t now);
int tmpfs_lookup(const struct tmpfs *fs, const struct tmpfs_name *name, uint64_t *id);
int tmpfs_read_dir(const struct tmpfs *fs, uint64_t id, uint64_t position, tmpfs_entry_fn *callback, void *context);
/* `link` is the target of a symbolic link, or NULL. */
int tmpfs_create(struct tmpfs *fs, const struct tmpfs_name *name, const struct tmpfs_changes *file, const char *link,
    uint64_t now, uint64_t *id);
int tmpfs_link(struct tmpfs *fs, uint64_t id, const struct tmpfs_name *name, uint64_t now);
int tmpfs_remove(struct tmpfs *fs, const struct tmpfs_name *name, uint64_t now);
int tmpfs_rename(struct tmpfs *fs, const struct tmpfs_name *from, const struct tmpfs_name *to, uint64_t now);
/* Frees a file whose last name was removed. */
int tmpfs_reclaim(struct tmpfs *fs, uint64_t id);
int tmpfs_read_link(const struct tmpfs *fs, uint64_t id, tmpfs_data_fn *callback, void *context);
int tmpfs_read(const struct tmpfs *fs, uint64_t id, uint64_t offset, void *data, size_t len, size_t *done);
int tmpfs_write(struct tmpfs *fs, uint64_t id, uint64_t offset, const void *data, size_t len, uint64_t now);
int tmpfs_resize(struct tmpfs *fs, uint64_t id, uint64_t size, uint64_t now);
int tmpfs_xattr(const struct tmpfs *fs, uint64_t id, const char *name, tmpfs_data_fn *callback, void *context);
int tmpfs_xattrs(const struct tmpfs *fs, uint64_t id, tmpfs_data_fn *callback, void *context);
int tmpfs_set_xattr(struct tmpfs *fs, uint64_t id, const char *name, const void *data, size_t len, uint64_t now);
int tmpfs_remove_xattr(struct tmpfs *fs, uint64_t id, const char *name, uint64_t now);

void *tmpfs_alloc(size_t size);
void tmpfs_free(void *data, size_t size);
void tmpfs_panic(void);
int tmpfs_register(void);
