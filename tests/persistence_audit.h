#ifndef TEST_PERSISTENCE_AUDIT_H
#define TEST_PERSISTENCE_AUDIT_H

#include <string.h>
#include <file/file_path.h>
#include <streams/file_stream.h>
#include <vfs/vfs_implementation.h>

static unsigned persistence_attempts;
static unsigned persistence_read_opens;
static bool persistence_reject_writes;

static struct retro_vfs_file_handle* RETRO_CALLCONV audit_open(
	const char* path, unsigned mode, unsigned hints)
{
	if (mode & RETRO_VFS_FILE_ACCESS_WRITE)
	{
		persistence_attempts++;
		if (persistence_reject_writes)
			return NULL;
	}
	else
		persistence_read_opens++;
	return (struct retro_vfs_file_handle*)retro_vfs_file_open_impl(path, mode, hints);
}

static int RETRO_CALLCONV audit_mkdir(const char* path)
{
	persistence_attempts++;
	return retro_vfs_mkdir_impl(path);
}

static int RETRO_CALLCONV audit_remove(const char* path)
{
	persistence_attempts++;
	return retro_vfs_file_remove_impl(path);
}

static int RETRO_CALLCONV audit_rename(const char* from, const char* to)
{
	persistence_attempts++;
	return retro_vfs_file_rename_impl(from, to);
}

static int64_t RETRO_CALLCONV audit_write(struct retro_vfs_file_handle* stream,
	const void* data, uint64_t len)
{
	persistence_attempts++;
	return retro_vfs_file_write_impl((libretro_vfs_implementation_file*)stream, data, len);
}

static int RETRO_CALLCONV audit_flush(struct retro_vfs_file_handle* stream)
{
	persistence_attempts++;
	return retro_vfs_file_flush_impl((libretro_vfs_implementation_file*)stream);
}

static void audit_persistence(bool enabled)
{
	struct retro_vfs_interface vfs;
	struct retro_vfs_interface_info info;
	memset(&vfs, 0, sizeof(vfs));
	vfs.open = audit_open;
	vfs.mkdir = audit_mkdir;
	vfs.remove = audit_remove;
	vfs.rename = audit_rename;
	vfs.write = audit_write;
	vfs.flush = audit_flush;
	vfs.stat = retro_vfs_stat_impl;
	info.required_interface_version = 3;
	info.iface = enabled ? &vfs : NULL;
	filestream_vfs_init(&info);
	path_vfs_init(&info);
	persistence_attempts = 0;
	persistence_read_opens = 0;
	persistence_reject_writes = false;
}

#endif
