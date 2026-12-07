/* Exercise the Save API over the libretro boundary with a resident core.
 * No console BIOS or content is needed. */
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include <libretro.h>

#ifdef _WIN32
#include <direct.h>
#include <windows.h>
#define sa_dlopen(path) LoadLibraryA(path)
#define sa_mkdir(path) _mkdir(path)
#define sa_isdir(st) (((st).st_mode & _S_IFMT) == _S_IFDIR)
typedef HMODULE sa_handle;
#else
#include <dlfcn.h>
#define sa_dlopen(path) dlopen((path), RTLD_NOW | RTLD_LOCAL)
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

struct sa_core
{
	sa_fn init;
	sa_fn deinit;
	sa_fn unload;
	sa_fn run;
	sa_load_t* load;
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

static bool sa_environment(unsigned cmd, void* data)
{
	struct retro_variable* var;
	struct retro_save_frontend_interface* save;
	switch (cmd)
	{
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
			return s_case->supported;
		case RETRO_ENVIRONMENT_GET_LOG_INTERFACE:
			((struct retro_log_callback*)data)->log = sa_log;
			return true;
		case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
		case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:
			*(const char**)data = s_system_dir;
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
			return var->value != NULL;
		case RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE:
			*(bool*)data = false;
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

static bool test_instance_startup(const struct sa_core* core,
	const char* scratch, const struct sa_case* test, bool boot)
{
	char path[1100];
	bool loaded;
	bool ok = true;
	unsigned i;

	s_case = test;
	s_gets = s_frames = 0;
	s_bad_get = s_missing_bios = false;
	sprintf(s_system_dir, "%s/%s", scratch, test->name);
	if (sa_mkdir(s_system_dir) != 0)
		goto setup_failed;
	if (boot)
	{
		sprintf(path, "%s/pcsx2", s_system_dir);
		if (sa_mkdir(path) != 0)
			goto setup_failed;
		sprintf(path, "%s/pcsx2/bios", s_system_dir);
		if (sa_mkdir(path) != 0)
			goto setup_failed;
		sprintf(path, "%s/pcsx2/bios/saveapi.bin", s_system_dir);
		if (!sa_write_bios(path))
			goto setup_failed;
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
		for (i = 0; i < 8; i++)
			core->run();
		printf("saveapi %s: %u frames presented\n", test->name, s_frames);
		if (s_frames != 8)
		{
			fprintf(stderr, "FAIL %s: expected 8 presented frames\n", test->name);
			ok = false;
		}
		core->unload();
	}
	core->deinit();
	if (s_gets != 1 || s_bad_get)
	{
		fprintf(stderr, "FAIL %s: expected one valid negotiation, saw %u GET (invalid: %u)\n",
			test->name, s_gets, (unsigned)s_bad_get);
		ok = false;
	}
	sa_marker("END");
	return ok;

setup_failed:
	fprintf(stderr, "FAIL %s: cannot set up system directory or BIOS (%d)\n", test->name, errno);
	return false;
}

int main(int argc, char** argv)
{
	static const struct sa_case reuse[] = {
		{ "boot-primary-first", RETRO_SAVE_INSTANCE_PRIMARY, true, false, true },
		{ "boot-secondary", RETRO_SAVE_INSTANCE_SECONDARY, true, false, false },
		{ "boot-primary-again", RETRO_SAVE_INSTANCE_PRIMARY, true, false, true }
	};
	struct sa_core core;
	sa_handle handle;
	sa_set_environment_t* set_environment;
	sa_set_video_t* set_video;
	sa_set_audio_t* set_audio;
	sa_set_audio_batch_t* set_audio_batch;
	sa_set_poll_t* set_poll;
	sa_set_input_t* set_input;
	unsigned i;
	bool ok = true;

	if (argc != 3 || strlen(argv[2]) + 48 >= sizeof(s_system_dir))
	{
		fprintf(stderr, "usage: saveapi <core> <scratch-dir>\n");
		return 2;
	}
	handle = sa_dlopen(argv[1]);
	if (!handle)
	{
		fprintf(stderr, "FAIL: cannot load %s\n", argv[1]);
		return 2;
	}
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
	core.load = (sa_load_t*)sa_sym(handle, "retro_load_game");
	if (!set_environment || !set_video || !set_audio || !set_audio_batch ||
		!set_poll || !set_input || !core.init || !core.deinit ||
		!core.unload || !core.run || !core.load)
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
	for (i = 0; i < sizeof(s_startup) / sizeof(s_startup[0]); i++)
		if (!test_instance_startup(&core, argv[2], &s_startup[i], false))
			ok = false;
	for (i = 0; i < sizeof(reuse) / sizeof(reuse[0]); i++)
		if (!test_instance_startup(&core, argv[2], &reuse[i], true))
			ok = false;
	if (ok)
		puts("saveapi: startup and resident-core reuse passed");
	return ok ? 0 : 1;
}
