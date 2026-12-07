/* Exercise the Save API over the libretro boundary with a resident core.
 * No console BIOS or content is needed. */
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include <libretro.h>

#ifdef _WIN32
#include <direct.h>
#include <windows.h>
#define sa_dlopen(path) LoadLibraryA(path)
#define sa_chdir(path) _chdir(path)
#define sa_mkdir(path) _mkdir(path)
#define sa_isdir(st) (((st).st_mode & _S_IFMT) == _S_IFDIR)
typedef HMODULE sa_handle;
#else
#include <dlfcn.h>
#include <unistd.h>
#define sa_dlopen(path) dlopen((path), RTLD_NOW | RTLD_LOCAL)
#define sa_chdir(path) chdir(path)
#define sa_mkdir(path) mkdir((path), 0755)
#define sa_isdir(st) S_ISDIR((st).st_mode)
typedef void* sa_handle;
#endif

typedef void (*sa_fn)(void);
typedef void sa_set_environment_t(retro_environment_t);
typedef void sa_set_video_t(retro_video_refresh_t);
typedef void sa_set_audio_t(retro_audio_sample_t);
typedef void sa_set_audio_batch_t(retro_audio_sample_batch_t);
typedef void sa_set_poll_t(retro_input_poll_t);
typedef void sa_set_input_t(retro_input_state_t);
typedef bool sa_load_t(const struct retro_game_info*);
typedef size_t sa_size_t(void);
typedef bool sa_serialize_t(void*, size_t);
typedef bool sa_unserialize_t(const void*, size_t);
typedef void* sa_memory_t(unsigned);

struct sa_core
{
	sa_fn init;
	sa_fn deinit;
	sa_fn unload;
	sa_fn run;
	sa_fn reset;
	sa_load_t* load;
	sa_size_t* state_size;
	sa_serialize_t* serialize;
	sa_unserialize_t* unserialize;
	sa_memory_t* memory;
};

struct sa_case
{
	const char* name;
	unsigned instance;
	bool supported;
	bool clear_capabilities;
	bool allow_dirs;
};

static const struct sa_case s_startup[] = {
	{ "primary", RETRO_SAVE_INSTANCE_PRIMARY, true, false, true },
	{ "secondary", RETRO_SAVE_INSTANCE_SECONDARY, true, false, false },
	{ "read-only", RETRO_SAVE_INSTANCE_READ_ONLY, true, true, false },
	{ "unknown", 77, true, true, false },
	{ "legacy", RETRO_SAVE_INSTANCE_SECONDARY, false, false, true }
};

static const struct sa_case s_lifecycle[] = {
	{ "failed-secondary", RETRO_SAVE_INSTANCE_SECONDARY, true, false, false },
	{ "boot-primary-first", RETRO_SAVE_INSTANCE_PRIMARY, true, false, true },
	{ "boot-secondary", RETRO_SAVE_INSTANCE_SECONDARY, true, false, false },
	{ "boot-primary-again", RETRO_SAVE_INSTANCE_PRIMARY, true, false, true },
	{ "failed-read-only", RETRO_SAVE_INSTANCE_READ_ONLY, true, true, false },
	{ "boot-legacy", RETRO_SAVE_INSTANCE_SECONDARY, false, false, true },
	{ "boot-read-only", RETRO_SAVE_INSTANCE_READ_ONLY, true, true, false },
	{ "failed-unknown", 77, true, true, false },
	{ "boot-unknown", 77, true, true, false },
	{ "boot-primary-last", RETRO_SAVE_INSTANCE_PRIMARY, true, false, true }
};

static const char* const s_folders[] = {
	"bios", "memcards", "cheats", "cheats_ws", "cheats_ni", "cache"
};

static const struct sa_case* s_case;
static char s_system_dir[1024];
static unsigned s_gets;
static unsigned s_frames;
static bool s_loading;
static bool s_bad_get;
static bool s_missing_bios;
static bool s_test_cards;
static bool s_shared_cards;
static bool s_refuse_set;
static bool s_clear_flags;
static bool s_clear_storage;
static bool s_bad_set;
static unsigned s_sets;
static const char* s_hdd_option;
static bool s_hdd_update;
static char s_save_dir[1100];
static retro_save_can_snapshot_t s_can_snapshot;

enum sa_cards_case
{
	SA_ORDINARY, SA_PYTHON1, SA_PYTHON1_DONGLE, SA_MULTITAP, SA_PARTIAL
};
static enum sa_cards_case s_card_case;
static char s_accepted_path[1100];
static bool s_multitap_queried;
/* Opt-in controls for the scratch-only card operation driver. */
static bool s_card_ops;
static bool s_optional_mounted;
static unsigned s_guest_writes;
static bool s_observe_vfs;
static unsigned s_vfs_mutations;

static int sa_vfs_mutation(const char* op, const char* path, const char* other)
{
	s_vfs_mutations++;
	fprintf(stderr, "saveapi VFS %s %s %s\n", op, path, other);
	return -1;
}

static struct retro_vfs_file_handle* RETRO_CALLCONV sa_vfs_open(
	const char* path, unsigned mode, unsigned hints)
{
	(void)hints;
	if (mode & RETRO_VFS_FILE_ACCESS_WRITE)
		sa_vfs_mutation("open", path, "");
	return NULL;
}

static int RETRO_CALLCONV sa_vfs_remove(const char* path)
{
	return sa_vfs_mutation("remove", path, "");
}

static int RETRO_CALLCONV sa_vfs_rename(const char* from, const char* to)
{
	return sa_vfs_mutation("rename", from, to);
}

static int RETRO_CALLCONV sa_vfs_mkdir(const char* path)
{
	return sa_vfs_mutation("mkdir", path, "");
}

static sa_fn sa_sym(sa_handle handle, const char* name)
{
#ifdef _WIN32
	return (sa_fn)GetProcAddress(handle, name);
#else
	void* obj = dlsym(handle, name);
	sa_fn fn = NULL;
	memcpy(&fn, &obj, sizeof(fn));
	return fn;
#endif
}

static void sa_log(enum retro_log_level level, const char* fmt, ...)
{
	va_list ap;
	if (s_card_ops)
	{
		if (!strcmp(fmt, "saveapi fixture wrote card1\n"))
			s_guest_writes |= 1;
		else if (!strcmp(fmt, "saveapi fixture wrote card2\n"))
			s_guest_writes |= 2;
		else if (!strcmp(fmt, "saveapi fixture mounted optional card\n"))
			s_optional_mounted = true;
	}
	if (level < RETRO_LOG_WARN)
		return;
	if (strstr(fmt, "Unable to auto locate a BIOS image"))
		s_missing_bios = true;
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
}

static void sa_video(const void* data, unsigned w, unsigned h, size_t pitch)
{
	(void)data; (void)w; (void)h; (void)pitch;
	s_frames++;
}

static void sa_audio(int16_t left, int16_t right) { (void)left; (void)right; }
static size_t sa_audio_batch(const int16_t* data, size_t n) { (void)data; return n; }
static void sa_poll(void) {}
static int16_t sa_input(unsigned p, unsigned d, unsigned i, unsigned id)
{
	(void)p; (void)d; (void)i; (void)id;
	return 0;
}

static void sa_marker(const char* event)
{
	fflush(stdout);
	printf("saveapi %s %s\n", event, s_case->name);
	fflush(stdout);
}

static unsigned sa_first_card(void)
{
	return s_shared_cards && s_card_case == SA_PYTHON1_DONGLE ? 1 : 0;
}

static bool sa_check_items(const struct retro_save_interface* save)
{
	unsigned i;
	const unsigned first = sa_first_card();
	const unsigned count = s_shared_cards ? 2 - first : 1;
	if (!save || save->interface_version != RETRO_SAVE_INTERFACE_VERSION ||
		save->num_items != count ||
		save->item_size != sizeof(struct retro_save_item) || !save->items ||
		!save->can_snapshot || save->request || save->get_result ||
		save->get_generation || save->loaded || save->legacy_load || save->redirect ||
		save->blob_size || save->blob_save || save->blob_load || save->entries ||
		save->frontend_event)
		return false;
	for (i = 0; i < save->num_items; i++)
	{
		const struct retro_save_item* item = &save->items[i];
		const bool slot2 = i + first == 1;
		const char* path = !s_shared_cards ? "derived.name.ps2" :
			slot2 ? "pcsx2/memcards/Mcd002.ps2" : "pcsx2/memcards/Mcd001.ps2";
		if (!item->id || strcmp(item->id, slot2 ? "card2" : "card1") ||
			!item->path || strcmp(item->path, path) ||
			item->root != (s_shared_cards ? RETRO_SAVE_ROOT_SYSTEM_DIR : RETRO_SAVE_ROOT_SAVE_DIR) ||
			item->scope != (s_shared_cards ? RETRO_SAVE_SCOPE_SHARED : RETRO_SAVE_SCOPE_CONTENT) ||
			(s_shared_cards && (!item->scope_key || !*item->scope_key)) ||
			item->storage != RETRO_SAVE_STORAGE_CORE_FILE ||
			item->legacy_memory != RETRO_SAVE_NO_LEGACY_MEMORY ||
			item->state_relation != RETRO_SAVE_STATE_NOT_IN_STATE ||
			item->flags != (s_clear_flags ? 0 : RETRO_SAVE_FLAG_UNLOAD_WRITES) ||
			item->role != RETRO_SAVE_ROLE_PROGRESS || item->write_timing != RETRO_SAVE_WRITE_THROUGH ||
			!item->format || strcmp(item->format, slot2 ? "psx:card" : "ps2:card") ||
			save->can_snapshot(i))
			return false;
	}
	return count != 2 || strcmp(save->items[0].scope_key, save->items[1].scope_key) != 0;
}

/* In the partial case the frontend keeps only submitted index 1. As in
 * the API, the original indices still address paths; omitted ones have none. */
static size_t RETRO_CALLCONV sa_partial_path(unsigned item, char* buf, size_t len)
{
	size_t size;
	if (item != 1 || !s_accepted_path[0])
		return 0;
	size = strlen(s_accepted_path);
	if (len)
	{
		const size_t n = size < len ? size : len - 1;
		memcpy(buf, s_accepted_path, n);
		buf[n] = '\0';
	}
	return size;
}

static bool sa_environment(unsigned cmd, void* data)
{
	static struct retro_vfs_interface vfs;
	struct retro_variable* var;
	struct retro_save_frontend_interface* save;
	switch (cmd)
	{
		case RETRO_ENVIRONMENT_GET_VFS_INTERFACE:
		{
			struct retro_vfs_interface_info* info = (struct retro_vfs_interface_info*)data;
			if (!s_observe_vfs || info->required_interface_version != 3)
				return false;
			/* The observer rejects fallback paths; it never lends a
			 * file handle. Plain paths take the real native backend. */
			vfs.open = sa_vfs_open;
			vfs.remove = sa_vfs_remove;
			vfs.rename = sa_vfs_rename;
			vfs.mkdir = sa_vfs_mkdir;
			info->iface = &vfs;
			return true;
		}
		case RETRO_ENVIRONMENT_GET_SAVE_FRONTEND_INTERFACE:
			if (!s_case)
			{
				fprintf(stderr, "FAIL: Save API GET before any load\n");
				s_bad_get = true;
				return false;
			}
			sa_marker("GET");
			s_gets++;
			save = (struct retro_save_frontend_interface*)data;
			if (!s_loading || !save ||
				save->interface_version != RETRO_SAVE_INTERFACE_VERSION ||
				save->storage_kinds != RETRO_SAVE_STORAGE_BIT(RETRO_SAVE_STORAGE_CORE_FILE) ||
				save->item_flags != RETRO_SAVE_FLAG_UNLOAD_WRITES ||
				save->instance || save->features || save->get_path ||
				save->notify || save->get_issues || save->compression)
			{
				s_bad_get = true;
				return false;
			}
			save->instance = s_case->instance;
			/* Instance policy does not depend on registration capabilities. */
			if (s_case->clear_capabilities)
			{
				save->interface_version = 0;
				save->storage_kinds = 0;
				save->item_flags = 0;
			}
			if (s_clear_flags)
				save->item_flags = 0;
			if (s_clear_storage)
				save->storage_kinds = 0;
			if (s_card_case == SA_PARTIAL)
				save->get_path = sa_partial_path;
			return s_case->supported;
		case RETRO_ENVIRONMENT_SET_SAVE_INTERFACE:
			s_sets++;
			if (!s_loading || s_gets != 1 || !s_case->supported)
				s_bad_set = true;
			if (s_test_cards)
			{
				const struct retro_save_interface* iface = (const struct retro_save_interface*)data;
				if (!sa_check_items(iface) ||
					(s_card_ops && s_card_case == SA_MULTITAP && !s_optional_mounted))
					s_bad_set = true;
				else if (!s_refuse_set)
				{
					s_can_snapshot = iface->can_snapshot;
					if (s_card_case == SA_PARTIAL)
						sprintf(s_accepted_path, "%s/%s", s_system_dir, iface->items[1].path);
				}
			}
			return !s_refuse_set;
		case RETRO_ENVIRONMENT_GET_LOG_INTERFACE:
			((struct retro_log_callback*)data)->log = sa_log;
			return true;
		case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
			*(const char**)data = s_system_dir;
			return true;
		case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:
			*(const char**)data = s_save_dir[0] ? s_save_dir : s_system_dir;
			return true;
		case RETRO_ENVIRONMENT_GET_LANGUAGE:
			*(unsigned*)data = RETRO_LANGUAGE_ENGLISH;
			return true;
		case RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION:
			*(unsigned*)data = 2;
			return true;
		case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT:
		case RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME:
		case RETRO_ENVIRONMENT_SET_HW_RENDER:
			return true;
		case RETRO_ENVIRONMENT_GET_VARIABLE:
			var = (struct retro_variable*)data;
			var->value = NULL;
			if (!strcmp(var->key, "pcsx2_bios"))
				var->value = "saveapi.bin";
			else if (!strcmp(var->key, "pcsx2_renderer"))
				var->value = "Software (SW)";
			else if (!strcmp(var->key, "pcsx2_fastboot"))
				var->value = "disabled";
			else if (!strcmp(var->key, "pcsx2_dev9_hdd"))
				var->value = s_hdd_option;
			else if (s_hdd_option && !strcmp(var->key, "pcsx2_dev9_hdd_size"))
				var->value = "8 GiB";
			else if (!strcmp(var->key, "pcsx2_shared_memory_cards"))
				var->value = !s_test_cards || s_shared_cards ? "enabled" : "disabled";
			else if (!strcmp(var->key, "pcsx2_multitap") && s_card_case == SA_MULTITAP)
			{
				s_multitap_queried = true;
				var->value = "port 1";
			}
			else if (s_card_ops && s_test_cards)
			{
				if (!strcmp(var->key, "saveapi_fixture_mount_optional") && s_card_case == SA_MULTITAP)
					var->value = "yes";
				else if (!strcmp(var->key, "saveapi_fixture_card_write"))
				{
					if (!s_case->supported || s_refuse_set)
						var->value = "card1";
					else if (s_card_case == SA_PARTIAL && !s_case->allow_dirs)
						var->value = "both";
				}
			}
			return var->value != NULL;
		case RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE:
			*(bool*)data = s_hdd_update;
			s_hdd_update = false;
			return true;
		default:
			return false;
	}
}

/* As in secondload: a ROMDIR and USA ROMVER in a synthetic 4 MiB ROM.
 * This fixture only needs to advance the VM, so reset branches to itself. */
static bool sa_write_bios(const char* path)
{
	static unsigned char rom[4 * 1024 * 1024];
	FILE* f;
	size_t written;
	rom[0] = rom[1] = 0xff;
	rom[3] = 0x10;       /* MIPS b . (0x1000ffff) */
	rom[0x100d] = 0x10;  /* RESET size: 0x1000 bytes */
	rom[0x101c] = 0x40;  /* ROMDIR size: 0x40 bytes */
	rom[0x102c] = 0x10;  /* ROMVER size: 0x10 bytes */
	memcpy(rom + 0x1000, "RESET", 5);
	memcpy(rom + 0x1010, "ROMDIR", 6);
	memcpy(rom + 0x1020, "ROMVER", 6);
	memcpy(rom + 0x1040, "0160AC20020207", 14);
	f = fopen(path, "wb");
	if (!f)
		return false;
	written = fwrite(rom, 1, sizeof(rom), f);
	return fclose(f) == 0 && written == sizeof(rom);
}

static bool sa_prepare_boot(const char* path)
{
	char bios[1100];
	sprintf(bios, "%s/pcsx2", path);
	if (sa_mkdir(bios) != 0)
		return false;
	sprintf(bios, "%s/pcsx2/bios", path);
	if (sa_mkdir(bios) != 0)
		return false;
	sprintf(bios, "%s/pcsx2/bios/saveapi.bin", path);
	return sa_write_bios(bios);
}

static bool sa_check_dir(const char* path, bool expected)
{
	struct stat st;
	int ret = stat(path, &st);
	if (expected ? (ret == 0 && sa_isdir(st)) : (ret != 0 && errno == ENOENT))
		return true;
	fprintf(stderr, "FAIL %s: expected %s to be %s\n",
		s_case->name, path, expected ? "a directory" : "absent");
	return false;
}

static bool sa_check_firmware(const char* ext, bool expected, long size)
{
	char path[1100];
	struct stat st;
	int ret;
	sprintf(path, "%s/pcsx2/bios/saveapi.%s", s_system_dir, ext);
	ret = stat(path, &st);
	if (expected ? ret == 0 && st.st_size == size : ret != 0 && errno == ENOENT)
		return true;
	fprintf(stderr, "FAIL %s: expected %s to be %s\n",
		s_case->name, path, expected ? "written in full" : "absent");
	return false;
}

static bool sa_write_image(const char* path, int byte, unsigned count);

static bool sa_prepare_startup(int flash_byte)
{
	char path[1100];
	if (sa_mkdir(s_system_dir))
		return false;
	if (flash_byte < 0)
		return true;
	sprintf(path, "%s/pcsx2/bios/saveapi.flash", s_system_dir);
	return sa_prepare_boot(s_system_dir) && sa_write_image(path, flash_byte, 528);
}

static bool sa_check_state(const struct sa_core* core)
{
	const size_t size = core->state_size();
	void* state = size ? malloc(size) : NULL;
	bool saved = false, restored = false;
	if (state && core->serialize(state, size))
	{
		/* The EE is parked. Change an otherwise unused byte of guest RAM
		 * and require the saved value to come back through the core. */
		unsigned char* ram = (unsigned char*)core->memory(RETRO_MEMORY_SYSTEM_RAM);
		if (ram)
		{
			unsigned char expected = ram[0x100000];
			saved = true;
			ram[0x100000] ^= 0xff;
			restored = core->unserialize(state, size) && ram[0x100000] == expected;
		}
	}
	free(state);
	printf("saveapi %s: state %lu bytes, saved %u, restored RAM %u\n",
		s_case->name, (unsigned long)size, (unsigned)saved, (unsigned)restored);
	return saved && restored;
}

static bool test_instance_startup(const struct sa_core* core,
	const char* scratch, const struct sa_case* test, int flash_byte, bool lifecycle)
{
	char path[1100];
	const bool boot = flash_byte >= 0;
	bool loaded;
	bool ok = true;
	unsigned i;

	s_case = test;
	s_gets = s_frames = s_sets = 0;
	s_vfs_mutations = 0;
	s_bad_get = s_missing_bios = s_bad_set = false;
	sprintf(s_system_dir, "%s/%s", scratch, test->name);
	if (!lifecycle && !sa_prepare_startup(flash_byte))
	{
		fprintf(stderr, "FAIL %s: cannot set up system directory or BIOS (%d)\n", test->name, errno);
		return false;
	}
	if (lifecycle)
	{
		sprintf(path, "%s/cwd", s_system_dir);
		if (sa_chdir(path))
		{
			fprintf(stderr, "FAIL %s: cannot enter %s (%d)\n", test->name, path, errno);
			return false;
		}
	}
	sa_marker("BEGIN");
	core->init();
	s_loading = true;
	loaded = core->load(NULL);
	s_loading = false;
	if (loaded != boot || (!boot && !s_missing_bios))
	{
		fprintf(stderr, "FAIL %s: expected %s, load returned %u, missing BIOS logged %u\n",
			test->name, boot ? "a boot" : "a missing BIOS", (unsigned)loaded, (unsigned)s_missing_bios);
		ok = false;
	}
	/* Check the startup folders before any frame or unload I/O. */
	for (i = boot ? 1 : 0; i < sizeof(s_folders) / sizeof(s_folders[0]); i++)
	{
		sprintf(path, "%s/pcsx2/%s", s_system_dir, s_folders[i]);
		if (!sa_check_dir(path, test->allow_dirs))
			ok = false;
	}
	if (!boot)
	{
		sprintf(path, "%s/pcsx2", s_system_dir);
		if (!sa_check_dir(path, test->allow_dirs))
			ok = false;
	}
	if (loaded)
	{
		ok = sa_check_firmware("mec", test->allow_dirs, 4) && ok;
		for (i = 0; i < 8; i++)
			core->run();
		printf("saveapi %s: %u frames presented\n", test->name, s_frames);
		if (s_frames != 8)
		{
			fprintf(stderr, "FAIL %s: expected 8 presented frames\n", test->name);
			ok = false;
		}
		if (lifecycle || !test->allow_dirs)
			core->reset();
		if (lifecycle)
		{
			core->run();
			ok = sa_check_state(core) && ok;
			i = s_frames;
			core->run();
			if (s_frames != i + 1)
				ok = false;
		}
		core->unload();
		ok = sa_check_firmware("nvm", test->allow_dirs, 1024) && ok;
	}
	core->deinit();
	if (lifecycle)
	{
		printf("saveapi %s: %u frontend VFS mutation attempts\n", test->name, s_vfs_mutations);
		if (s_vfs_mutations)
			ok = false;
	}
	if (s_gets != 1 || s_bad_get || s_bad_set || ((!boot || !test->allow_dirs) && s_sets))
	{
		fprintf(stderr, "FAIL %s: expected one valid negotiation, saw %u GET (invalid: %u)\n",
			test->name, s_gets, (unsigned)s_bad_get);
		ok = false;
	}
	sa_marker("END");
	return ok;
}

static bool sa_write_image(const char* path, int byte, unsigned count)
{
	unsigned char block[2048];
	bool ok = true;
	FILE* f = fopen(path, "wb");
	if (!f)
		return false;
	memset(block, byte, sizeof(block));
	while (ok && count--)
		ok = fwrite(block, 1, sizeof(block), f) == sizeof(block);
	return fclose(f) == 0 && ok;
}

static bool sa_image_is(const char* path, int byte, unsigned size, bool guest_write)
{
	unsigned char block[2048];
	unsigned i;
	bool ok = true;
	FILE* f = fopen(path, "rb");
	if (!f)
		return false;
	while (ok && size)
	{
		ok = fread(block, 1, sizeof(block), f) == sizeof(block);
		if (guest_write)
		{
			ok = ok && block[0] == 0x24;
			block[0] = (unsigned char)byte;
			guest_write = false;
		}
		for (i = 0; ok && i < sizeof(block); i++)
			ok = block[i] == byte;
		size -= sizeof(block);
	}
	ok = ok && fgetc(f) == EOF && !ferror(f);
	return fclose(f) == 0 && ok;
}

static bool test_card_descriptors(const struct sa_core* core, const char* scratch,
	const struct sa_case* test, bool shared, bool refuse, bool clear_flags, bool clear_storage,
	enum sa_cards_case card_case)
{
	char disc[1100], card1[1200], card2[1200], special[1100];
	struct retro_game_info info;
	bool loaded, ok;
	unsigned i, count, writes = 0;
	const bool python = card_case == SA_PYTHON1 || card_case == SA_PYTHON1_DONGLE;
	const bool dongle = card_case == SA_PYTHON1_DONGLE;
	const unsigned expected_sets = test->supported && !clear_storage ? 1 : 0;

	s_case = test;
	s_test_cards = true;
	s_shared_cards = shared;
	s_refuse_set = refuse;
	s_clear_flags = clear_flags;
	s_clear_storage = clear_storage;
	s_card_case = card_case;
	s_accepted_path[0] = '\0';
	s_multitap_queried = false;
	s_optional_mounted = false;
	s_guest_writes = 0;
	s_can_snapshot = NULL;
	s_gets = s_sets = s_frames = 0;
	s_bad_get = s_bad_set = false;
	count = shared ? 2 - sa_first_card() : 1;
	sprintf(s_system_dir, "%s/%s", scratch, test->name);
	sprintf(s_save_dir, "%s/saves", s_system_dir);
	sprintf(disc, "%s/derived.name.%s", s_system_dir, python ? "py1" : "iso");
	if (sa_mkdir(s_system_dir) || !sa_prepare_boot(s_system_dir) ||
		sa_mkdir(s_save_dir))
		goto setup_failed;
	if (python)
	{
		FILE* f;
		bool written;
		sprintf(special, "%s/board.img", s_system_dir);
		if (!sa_write_image(special, 0, 64))
			goto setup_failed;
		sprintf(special, "%s/arcade.bin", s_system_dir);
		if (dongle && !sa_write_image(special, 0xa5, 8))
			goto setup_failed;
		f = fopen(disc, "wb");
		if (!f)
			goto setup_failed;
		written = fputs("[Game]\nCfImagePath=board.img\n", f) >= 0 &&
			(!dongle || fputs("MemoryCardDonglePath=arcade.bin\n", f) >= 0);
		if (fclose(f) || !written)
			goto setup_failed;
	}
	else if (!sa_write_image(disc, 0, 64))
		goto setup_failed;
	if (shared)
	{
		sprintf(card2, "%s/pcsx2/memcards", s_system_dir);
		if (sa_mkdir(card2))
			goto setup_failed;
		sprintf(card1, "%s/pcsx2/memcards/Mcd001.ps2", s_system_dir);
		sprintf(card2, "%s/pcsx2/memcards/Mcd002.ps2", s_system_dir);
		if (!sa_write_image(card2, 0xa5, 64))
			goto setup_failed;
		if (card_case == SA_PARTIAL && !sa_write_image(card1, 0xff, 8 * 528))
			goto setup_failed;
		if (card_case == SA_MULTITAP)
		{
			sprintf(special, "%s/pcsx2/memcards/Mcd-Multitap1-Slot02.ps2", s_system_dir);
			if (!sa_write_image(special, 0x36, 64))
				goto setup_failed;
		}
	}
	else
		sprintf(card1, "%s/derived.name.ps2", s_save_dir);
	memset(&info, 0, sizeof(info));
	info.path = disc;
	sa_marker("BEGIN");
	core->init();
	s_loading = true;
	loaded = core->load(&info);
	s_loading = false;
	sa_marker("LOADED");
	ok = loaded && s_gets == 1 && !s_bad_get && !s_bad_set && s_sets == expected_sets;
	if (s_card_ops)
	{
		if (!test->supported || refuse)
			writes = 1;
		else if (card_case == SA_PARTIAL && !test->allow_dirs)
			writes = 3;
		ok = s_guest_writes == writes &&
			(s_optional_mounted == (card_case == SA_MULTITAP)) && ok;
	}
	if (loaded)
	{
		if (dongle)
		{
			struct stat st;
			sprintf(special, "%s/arcade.binx", s_system_dir);
			ok = (stat(special, &st) == 0) == shared && ok;
		}
		if (card_case == SA_PARTIAL)
		{
			char resolved[1200];
			ok = !sa_partial_path(0, resolved, sizeof(resolved)) && ok;
			ok = sa_partial_path(1, resolved, sizeof(resolved)) == strlen(card2) &&
				!strcmp(resolved, card2) && ok;
		}
		core->run();
		if (s_can_snapshot)
			for (i = 0; i < count; i++)
				ok = !s_can_snapshot(i) && ok;
		core->unload();
		if (s_can_snapshot)
			for (i = 0; i < count; i++)
				ok = s_can_snapshot(i) && ok;
		if (dongle)
		{
			sprintf(special, "%s/arcade.bin", s_system_dir);
			ok = sa_image_is(special, 0xa5, 8 * 2048, false) && ok;
		}
		if (card_case == SA_MULTITAP)
			ok = s_multitap_queried && sa_image_is(special, 0x36, 0x20000, false) && ok;
		if (!(dongle && shared))
			ok = sa_image_is(card1, 0xff, 8 * 1081344, (writes & 1) && test->allow_dirs) && ok;
		if (shared)
			ok = sa_image_is(card2, 0xa5, 0x20000, (writes & 2) && test->allow_dirs) && ok;
		else
		{
			struct stat st;
			sprintf(card2, "%s/Mcd002.ps2", s_save_dir);
			ok = stat(card2, &st) != 0 && errno == ENOENT && ok;
		}
	}
	core->deinit();
	ok = s_sets == expected_sets && !s_bad_set && s_gets == 1 && !s_bad_get && ok;
	sa_marker("END");
	printf("%s %s: %u SET (expected %u), bad SET %u, loaded %u, frames %u\n",
		ok ? "ok" : "FAIL", test->name, s_sets, expected_sets, (unsigned)s_bad_set,
		(unsigned)loaded, s_frames);
	if (s_card_ops && (writes || card_case == SA_MULTITAP))
		printf("%s %s: guest write mask %u (expected %u), optional mounted %u\n",
			ok ? "ok" : "FAIL", test->name, s_guest_writes, writes, (unsigned)s_optional_mounted);
	return ok;

setup_failed:
	fprintf(stderr, "FAIL %s: cannot set up descriptor fixture (%d)\n", test->name, errno);
	return false;
}

static bool test_hdd(const struct sa_core* core, const char* scratch,
	const struct sa_case* test, bool existing, bool python2, bool runtime_only)
{
	struct retro_game_info info;
	char path[1100], desc[1100];
	bool loaded, ok;
	unsigned i;
	FILE* f;
	struct stat st;

	s_case = test;
	s_gets = s_sets = s_frames = 0;
	s_bad_get = s_bad_set = false;
	sprintf(s_system_dir, "%s/%s", scratch, test->name);
	if (sa_mkdir(s_system_dir) || !sa_prepare_boot(s_system_dir))
		return false;
	sprintf(path, "%s/pcsx2/DEV9hdd.raw", s_system_dir);
	if (existing && !sa_write_image(path, 0x57, 32))
		return false;
	if (python2)
	{
		sprintf(desc, "%s/board.py2", s_system_dir);
		f = fopen(desc, "wb");
		if (!f)
			return false;
		ok = fputs("[Game]\nHddImagePath=pcsx2/DEV9hdd.raw\n", f) >= 0;
		if (fclose(f) || !ok)
			return false;
		memset(&info, 0, sizeof(info));
		info.path = desc;
	}
	s_hdd_option = runtime_only ? "disabled" : "enabled";
	sa_marker("BEGIN");
	core->init();
	s_loading = true;
	loaded = core->load(python2 ? &info : NULL);
	s_loading = false;
	sa_marker("LOADED");
	if (loaded)
	{
		for (i = 0; i < 8; i++)
			core->run();
		if (runtime_only || (existing && !python2))
		{
			if (!runtime_only)
			{
				s_hdd_option = "disabled";
				s_hdd_update = true;
				for (i = 0; i < 8; i++)
					core->run();
			}
			sa_marker("REOPEN");
			s_hdd_option = "enabled";
			s_hdd_update = true;
			for (i = 0; i < 8; i++)
				core->run();
		}
		core->unload();
	}
	core->deinit();
	sa_marker("END");
	s_hdd_option = NULL;
	s_hdd_update = false;
	ok = loaded && s_gets == 1 && !s_bad_get;
	if (existing)
		ok = sa_image_is(path, 0x57, 65536, false) && ok;
	else
	{
		const bool present = stat(path, &st) == 0;
		ok = (test->allow_dirs ? present && st.st_size > 0 : !present && errno == ENOENT) && ok;
	}
	printf("%s %s: loaded %u, frames %u\n",
		ok ? "ok" : "FAIL", test->name, (unsigned)loaded, s_frames);
	return ok;
}

int main(int argc, char** argv)
{
	static const struct sa_case reuse[] = {
		{ "boot-primary-first", RETRO_SAVE_INSTANCE_PRIMARY, true, false, true },
		{ "boot-secondary", RETRO_SAVE_INSTANCE_SECONDARY, true, false, false },
		{ "boot-primary-again", RETRO_SAVE_INSTANCE_PRIMARY, true, false, true }
	};
	static const struct sa_case descriptor[] = {
		{ "cards-shared", RETRO_SAVE_INSTANCE_PRIMARY, true, false, true },
		{ "cards-per-game", RETRO_SAVE_INSTANCE_PRIMARY, true, false, true },
		{ "cards-refused", RETRO_SAVE_INSTANCE_PRIMARY, true, false, true },
		{ "cards-no-flags", RETRO_SAVE_INSTANCE_PRIMARY, true, false, true },
		{ "cards-no-storage", RETRO_SAVE_INSTANCE_PRIMARY, true, false, true },
		{ "cards-legacy", RETRO_SAVE_INSTANCE_SECONDARY, false, false, true }
	};
	static const struct sa_case hdd[] = {
		{ "hdd-missing-primary", RETRO_SAVE_INSTANCE_PRIMARY, true, false, true },
		{ "hdd-missing-secondary", RETRO_SAVE_INSTANCE_SECONDARY, true, false, false },
		{ "hdd-existing-secondary", RETRO_SAVE_INSTANCE_SECONDARY, true, false, false },
		{ "hdd-python2-secondary", RETRO_SAVE_INSTANCE_SECONDARY, true, false, false },
		{ "hdd-runtime-secondary", RETRO_SAVE_INSTANCE_SECONDARY, true, false, false }
	};
	static const struct
	{
		struct sa_case test;
		enum sa_cards_case card_case;
		bool shared;
	} special[] = {
		{ { "cards-python1-ordinary", RETRO_SAVE_INSTANCE_PRIMARY, true, false, true }, SA_PYTHON1, true },
		{ { "cards-python1-dongle", RETRO_SAVE_INSTANCE_PRIMARY, true, false, true }, SA_PYTHON1_DONGLE, true },
		{ { "cards-python1-per-game", RETRO_SAVE_INSTANCE_PRIMARY, true, false, true }, SA_PYTHON1_DONGLE, false },
		{ { "cards-multitap", RETRO_SAVE_INSTANCE_PRIMARY, true, false, true }, SA_MULTITAP, true },
		{ { "cards-partial", RETRO_SAVE_INSTANCE_PRIMARY, true, false, true }, SA_PARTIAL, true },
		{ { "cards-partial-secondary", RETRO_SAVE_INSTANCE_SECONDARY, true, false, false }, SA_PARTIAL, true },
		{ { "cards-partial-readonly", RETRO_SAVE_INSTANCE_READ_ONLY, true, false, false }, SA_PARTIAL, true },
		{ { "cards-partial-unknown", 77, true, false, false }, SA_PARTIAL, true }
	};
	struct sa_core core;
	sa_handle handle;
	sa_set_environment_t* set_environment;
	sa_set_video_t* set_video;
	sa_set_audio_t* set_audio;
	sa_set_audio_batch_t* set_audio_batch;
	sa_set_poll_t* set_poll;
	sa_set_input_t* set_input;
	const char* card_ops = getenv("LRPS2_SAVEAPI_CARD_OPS");
	unsigned i;
	bool ok = true;
	bool lifecycle = argc == 4 && !strcmp(argv[3], "--lifecycle");
	bool prepare = argc == 4 && !strcmp(argv[3], "--prepare-lifecycle");
	bool probe_vfs = argc == 4 && !strcmp(argv[3], "--probe-vfs");

	if ((argc != 3 && !lifecycle && !prepare && !probe_vfs) ||
		strlen(argv[2]) + 48 >= sizeof(s_system_dir))
	{
		fprintf(stderr, "usage: saveapi <core> <scratch-dir> [--prepare-lifecycle|--lifecycle|--probe-vfs]\n");
		return 2;
	}
	if (prepare)
	{
		for (i = 0; i < sizeof(s_lifecycle) / sizeof(s_lifecycle[0]); i++)
		{
			const char* name = s_lifecycle[i].name;
			char path[1100];
			sprintf(s_system_dir, "%s/%s", argv[2], name);
			if (!sa_prepare_startup(!strncmp(name, "boot-", 5) ? (int)i + 1 : -1))
				return 1;
			sprintf(path, "%s/cwd", s_system_dir);
			if (sa_mkdir(path))
				return 1;
			sprintf(path, "%s/cwd/eeprom.dat", s_system_dir);
			if (!sa_write_image(path, 0x36, 1))
				return 1;
		}
		return 0;
	}
	handle = sa_dlopen(argv[1]);
	if (!handle)
	{
		fprintf(stderr, "FAIL: cannot load %s\n", argv[1]);
		return 2;
	}
	s_card_ops = card_ops && !strcmp(card_ops, "1");
	s_observe_vfs = lifecycle || probe_vfs;
	set_environment = (sa_set_environment_t*)sa_sym(handle, "retro_set_environment");
	set_video = (sa_set_video_t*)sa_sym(handle, "retro_set_video_refresh");
	set_audio = (sa_set_audio_t*)sa_sym(handle, "retro_set_audio_sample");
	set_audio_batch = (sa_set_audio_batch_t*)sa_sym(handle, "retro_set_audio_sample_batch");
	set_poll = (sa_set_poll_t*)sa_sym(handle, "retro_set_input_poll");
	set_input = (sa_set_input_t*)sa_sym(handle, "retro_set_input_state");
	core.init = sa_sym(handle, "retro_init");
	core.deinit = sa_sym(handle, "retro_deinit");
	core.unload = sa_sym(handle, "retro_unload_game");
	core.run = sa_sym(handle, "retro_run");
	core.reset = sa_sym(handle, "retro_reset");
	core.load = (sa_load_t*)sa_sym(handle, "retro_load_game");
	core.state_size = (sa_size_t*)sa_sym(handle, "retro_serialize_size");
	core.serialize = (sa_serialize_t*)sa_sym(handle, "retro_serialize");
	core.unserialize = (sa_unserialize_t*)sa_sym(handle, "retro_unserialize");
	core.memory = (sa_memory_t*)sa_sym(handle, "retro_get_memory_data");
	if (!set_environment || !set_video || !set_audio || !set_audio_batch ||
		!set_poll || !set_input || !core.init || !core.deinit ||
		!core.unload || !core.run || !core.reset || !core.load ||
		!core.state_size || !core.serialize || !core.unserialize || !core.memory)
	{
		fprintf(stderr, "FAIL: core is missing a libretro export\n");
		return 2;
	}
	set_environment(sa_environment);
	if (s_bad_get)
		ok = false;
	set_video(sa_video);
	set_audio(sa_audio);
	set_audio_batch(sa_audio_batch);
	set_poll(sa_poll);
	set_input(sa_input);
	if (probe_vfs)
	{
		struct retro_game_info info;
		char disc[1100];
		s_test_cards = s_clear_storage = true;
		strcpy(s_save_dir, "fixture://saves");
		for (i = 0; i < 2; i++)
		{
			bool loaded;
			s_case = &s_startup[i];
			sprintf(s_system_dir, "%s/%s", argv[2], s_case->name);
			sprintf(disc, "%s/vfs.iso", s_system_dir);
			if (sa_mkdir(s_system_dir) || !sa_prepare_boot(s_system_dir) ||
				!sa_write_image(disc, 0, 64))
				return 1;
			memset(&info, 0, sizeof(info));
			info.path = disc;
			s_gets = s_vfs_mutations = 0;
			s_bad_get = false;
			core.init();
			s_loading = true;
			loaded = core.load(&info);
			s_loading = false;
			if (loaded)
				core.unload();
			core.deinit();
			printf("saveapi VFS probe %s: %u mutation attempts\n", s_case->name, s_vfs_mutations);
			ok = loaded && s_gets == 1 && !s_bad_get &&
				(s_vfs_mutations != 0) == s_case->allow_dirs && ok;
		}
		return ok ? 0 : 1;
	}
	if (lifecycle)
	{
		sprintf(s_save_dir, "%s/saves", argv[2]);
		for (i = 0; i < sizeof(s_lifecycle) / sizeof(s_lifecycle[0]); i++)
			if (!test_instance_startup(&core, argv[2], &s_lifecycle[i],
					!strncmp(s_lifecycle[i].name, "boot-", 5) ? (int)i + 1 : -1, true))
				ok = false;
		return ok ? 0 : 1;
	}
	for (i = 0; i < sizeof(s_startup) / sizeof(s_startup[0]); i++)
		if (!test_instance_startup(&core, argv[2], &s_startup[i], -1, false))
			ok = false;
	for (i = 0; i < sizeof(reuse) / sizeof(reuse[0]); i++)
		if (!test_instance_startup(&core, argv[2], &reuse[i], (int)(i + 1) * 0x11, false))
			ok = false;
	for (i = 0; i < sizeof(descriptor) / sizeof(descriptor[0]); i++)
		if (!test_card_descriptors(&core, argv[2], &descriptor[i], i != 1, i == 2, i == 3, i == 4, SA_ORDINARY))
			ok = false;
	for (i = 0; i < sizeof(special) / sizeof(special[0]); i++)
		if (!test_card_descriptors(&core, argv[2], &special[i].test, special[i].shared,
				false, false, false, special[i].card_case))
			ok = false;
	if (ok)
		puts("saveapi: startup, resident-core reuse and card descriptors passed");
	for (i = 0; i < sizeof(hdd) / sizeof(hdd[0]); i++)
		if (!test_hdd(&core, argv[2], &hdd[i], i == 2 || i == 3, i == 3, i == 4))
			ok = false;
	return ok ? 0 : 1;
}
