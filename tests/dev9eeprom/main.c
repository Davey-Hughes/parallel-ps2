/* pcsx2/DEV9/DEV9.c, the real unit built as C89: the EEPROM a game reads
 * the console's MAC address from. An eeprom.dat in the working directory
 * is mapped over the built-in one when it holds all 64 bytes; anything
 * else -- no file, an empty or short one, a FIFO -- leaves the built-in
 * EEPROM in place. A short file used to be mapped anyway and faulted on
 * the first read past its end, a FIFO's failed map was taken as the
 * EEPROM, and every boot leaked the file and its mapping. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <libretro.h>
#ifdef _WIN32
#include <direct.h>
#include <windows.h>
#define chdir _chdir
#define mkdir_dir(p) _mkdir(p)
#else
#include <sys/types.h>
#include <sys/stat.h>
#include <unistd.h>
#include <dirent.h>
#include <fcntl.h>
#include <memmap.h>
#define mkdir_dir(p) mkdir(p, 0755)
#endif

#include "DEV9/DEV9.h"
#include "DEV9/DEV9mmio.h"
#include "Config.h"
#include "DEV9/ATA/ATA.h"
#include "../persistence_audit.h"

/* Count native EEPROM access requests even if the OS refuses them. */
static unsigned writable_eeprom_requests;
#ifdef _WIN32
static HANDLE audit_eeprom_open(LPCWSTR path, DWORD access, DWORD sharing,
	LPSECURITY_ATTRIBUTES security, DWORD disposition, DWORD flags, HANDLE template)
{
	if (access & GENERIC_WRITE)
		writable_eeprom_requests++;
	return CreateFileW(path, access, sharing, security, disposition, flags, template);
}

static LPVOID audit_eeprom_map(HANDLE file, DWORD access, DWORD high, DWORD low, SIZE_T size)
{
	if (access & FILE_MAP_WRITE)
		writable_eeprom_requests++;
	return MapViewOfFile(file, access, high, low, size);
}

static HANDLE audit_eeprom_mapping(HANDLE file, LPSECURITY_ATTRIBUTES security,
	DWORD protection, DWORD high, DWORD low, LPCWSTR name)
{
	if (protection & PAGE_READWRITE)
		writable_eeprom_requests++;
	return CreateFileMappingW(file, security, protection, high, low, name);
}

#define CreateFileW audit_eeprom_open
#define CreateFileMappingW audit_eeprom_mapping
#define MapViewOfFile audit_eeprom_map
#elif defined(HAVE_MMAN)
static int audit_eeprom_open(const char* path, int flags, mode_t mode)
{
	if ((flags & O_ACCMODE) != O_RDONLY)
		writable_eeprom_requests++;
	return open(path, flags, mode);
}

static void* audit_eeprom_map(void* addr, size_t len, int prot, int flags, int fd, off_t offset)
{
	if ((prot & PROT_WRITE) && (flags & MAP_SHARED))
		writable_eeprom_requests++;
	return mmap(addr, len, prot, flags, fd, offset);
}

#define open audit_eeprom_open
#define mmap audit_eeprom_map
#endif
#include "../../pcsx2/DEV9/DEV9.c"
#undef CreateFileW
#undef CreateFileMappingW
#undef MapViewOfFile
#undef open
#undef mmap

/* What DEV9.c, flash.c and smap.c reach outside themselves. */
Pcsx2Config EmuConfig;
struct EmuFoldersData EmuFolders;
char BiosPath[16];
static bool persistence_allowed = true;
bool emu_persistence_allowed(void) { return persistence_allowed; }
static void RETRO_CALLCONV quiet(enum retro_log_level level, const char* fmt, ...) { (void)level; (void)fmt; }
retro_log_printf_t log_cb = quiet;
void dev9Irq(int cycles) { (void)cycles; }

static ata_state_t* the_ata;
ata_state_t* ata_new(void) { the_ata = (ata_state_t*)calloc(1, sizeof(*the_ata)); return the_ata; }
void ata_free(ata_state_t* ata) { free(ata); }
int ata_open(ata_state_t* ata, const char* hddPath, uint64_t size_sectors, bool read_only)
{
	(void)ata; (void)hddPath; (void)size_sectors; (void)read_only;
	return -1;
}
void ata_close(ata_state_t* ata) { (void)ata; }
bool ata_load_hdd_id(ata_state_t* ata, const char* path) { (void)ata; (void)path; return false; }
void ata_hard_reset(ata_state_t* ata) { (void)ata; }
uint16_t ata_read16(ata_state_t* ata, uint32_t addr) { (void)ata; (void)addr; return 0; }
void ata_write16(ata_state_t* ata, uint32_t addr, uint16_t value) { (void)ata; (void)addr; (void)value; }
void ata_async(ata_state_t* ata, uint32_t cycles) { (void)ata; (void)cycles; }
void ata_read_dma8_mem(ata_state_t* ata, uint8_t* pMem, int size) { (void)ata; (void)pMem; (void)size; }
void ata_read_pump(ata_state_t* ata) { (void)ata; }
int ata_read_ready(ata_state_t* ata) { (void)ata; return 0; }
void ata_write_pump(ata_state_t* ata) { (void)ata; }
int ata_write_landed(ata_state_t* ata) { (void)ata; return 0; }
void ata_write_dma8_mem(ata_state_t* ata, uint8_t* pMem, int size) { (void)ata; (void)pMem; (void)size; }

void tx_put(const void* head, int head_len, const void* tail, int tail_len) { (void)head; (void)head_len; (void)tail; (void)tail_len; }
void ad_reset(void) { }
bool net_rx_deliver(void) { return false; }
void InitNet(void) { }
void ReconfigureLiveNet(const struct Pcsx2Config* old_config) { (void)old_config; }
void TermNet(void) { }

static int failures;
static void check(int ok, const char* what)
{
	printf("  %s: %s\n", ok ? "ok" : "FAIL", what);
	if (!ok)
		failures++;
}

/* The built-in EEPROM's first word, as a game reads it. */
#define BUILTIN_WORD0 0x6D76

/* A fresh directory to hold this case's eeprom.dat, made current. */
static void enter_case(const char* name)
{
	mkdir_dir(name);
	if (chdir(name) != 0)
	{
		printf("  FAIL: cannot enter %s\n", name);
		exit(1);
	}
}

static void leave_case(void)
{
	if (chdir("..") != 0)
		exit(1);
}

static void write_file(const char* path, const unsigned char* bytes, size_t size)
{
	FILE* f = fopen(path, "wb");
	if (!f)
	{
		printf("  FAIL: cannot write %s\n", path);
		exit(1);
	}
	if (size)
		fwrite(bytes, 1, size, f);
	fclose(f);
}

/* Every word of the EEPROM, read the way the bit-banged reader does:
 * one u16 at a time across all 32. A map that is not the EEPROM's
 * faults here. */
static unsigned sum_eeprom(void)
{
	unsigned sum = 0;
	int i;
	for (i = 0; i < 32; i++)
		sum += dev9.eeprom[i];
	return sum;
}

/* One boot and shutdown: what the EEPROM's first word is, after reading
 * all of it. */
static unsigned boot_word0(void)
{
	unsigned word0;
	if (DEV9init() != 0)
	{
		printf("  FAIL: DEV9init\n");
		exit(1);
	}
	sum_eeprom();
	word0 = dev9.eeprom[0];
	DEV9shutdown();
	return word0;
}

static int same_file(const char* path, const unsigned char* bytes, size_t size)
{
	unsigned char buf[528];
	FILE* f = fopen(path, "rb");
	int same;
	if (!f)
		return 0;
	same = fread(buf, 1, size, f) == size && !memcmp(buf, bytes, size) &&
		fgetc(f) == EOF && !ferror(f);
	fclose(f);
	return same;
}

static void mutate_eeprom(void)
{
	u16 before = dev9.eeprom[0];
	dev9.eeprom_state = EEPROM_TDATA;
	dev9.eeprom_command = 1;
	dev9.eeprom_address = dev9.eeprom_bit = 0;
	DEV9write16(SPD_R_PIO_DATA, (before & 0x8000) ? 0x00c0 : 0x80c0);
	check(dev9.eeprom[0] != before, "guest write changes the live EEPROM");
}

static void test_transient_eeprom(const unsigned char* full)
{
	enter_case("transient-none");
	/* The writable primary fallback must not seed later secondary boots. */
	DEV9init();
	mutate_eeprom();
	DEV9shutdown();
	check(boot_word0() != BUILTIN_WORD0, "primary fallback keeps its guest mutation across boots");
	persistence_allowed = false;
	writable_eeprom_requests = 0;
	check(boot_word0() == BUILTIN_WORD0, "transient fallback starts from original built-in bytes");
	DEV9init();
	mutate_eeprom();
	DEV9shutdown();
	check(boot_word0() == BUILTIN_WORD0 && !path_is_valid("eeprom.dat"),
		"transient fallback mutations are discarded and no file is created");
	leave_case();

	enter_case("transient-whole");
	write_file("eeprom.dat", full, 64);
	DEV9init();
	check(!memcmp(dev9.eeprom, full, 64), "all 64 EEPROM bytes load in transient mode");
	mutate_eeprom();
	DEV9shutdown();
	check(same_file("eeprom.dat", full, 64), "transient mutation leaves existing EEPROM intact");
	check(boot_word0() == (unsigned)(full[0] | (full[1] << 8)),
		"a later boot reloads EEPROM from disk");
#ifdef _WIN32
	{
		HANDLE reader = CreateFileW(L"eeprom.dat", GENERIC_READ, FILE_SHARE_READ,
			NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
		check(reader != INVALID_HANDLE_VALUE &&
			boot_word0() == (unsigned)(full[0] | (full[1] << 8)),
			"existing read-only sharing permits transient EEPROM load");
		if (reader != INVALID_HANDLE_VALUE)
			CloseHandle(reader);
	}
#endif
	leave_case();

	enter_case("transient-short");
	write_file("eeprom.dat", full, 10);
	check(boot_word0() == BUILTIN_WORD0 && same_file("eeprom.dat", full, 10),
		"short EEPROM falls back without changing the file");
	leave_case();

#ifndef _WIN32
	enter_case("transient-fifo");
	if (mkfifo("eeprom.dat", 0644) == 0)
	{
		alarm(5);
		check(boot_word0() == BUILTIN_WORD0, "transient FIFO falls back without blocking");
		alarm(0);
		remove("eeprom.dat");
	}
	leave_case();
#endif
	check(!writable_eeprom_requests, "no transient writable EEPROM open or shared map requested");
	persistence_allowed = true;

	enter_case("primary-write");
	write_file("eeprom.dat", full, 64);
	DEV9init();
	mutate_eeprom();
	DEV9shutdown();
	check(writable_eeprom_requests >= 2 && !same_file("eeprom.dat", full, 64),
		"primary EEPROM still requests a writable handle and shared map and persists its mutation");
	leave_case();
}

static void flash_address(unsigned page)
{
	FLASHwrite32(FLASH_R_ADDR, 0x100, 4);
	FLASHwrite32(FLASH_R_ADDR, page, 4);
}

static unsigned flash_read_first(unsigned page)
{
	FLASHwrite32(FLASH_R_CMD, SM_CMD_READ1, 4);
	flash_address(page);
	return FLASHread32(FLASH_R_DATA, 4);
}

static void flash_program(unsigned page, unsigned word)
{
	FLASHwrite32(FLASH_R_CMD, SM_CMD_WRITEDATA, 4);
	flash_address(page);
	FLASHwrite32(FLASH_R_DATA, word, 4);
	FLASHwrite32(FLASH_R_CMD, SM_CMD_PROGRAMPAGE, 4);
}

static void test_flash(bool existing, bool primary)
{
	unsigned char image[528];
	unsigned original = existing || primary ? 0x3c3c3c3cu : 0xffffffffu;
	const unsigned program = 0x12345678;
	unsigned reads_before_reset;
	FILE* f;
	unsigned saved = 0;

	enter_case(primary ? "flash-primary" : existing ? "flash-existing" : "flash-missing");
	strcpy(BiosPath, "stale.bin");
	memset(image, 0x3c, sizeof(image));
	write_file("stale.flash", image, sizeof(image));
	if (existing)
		write_file("bios.flash", image, sizeof(image));
	if (primary)
		write_file("flash.dat", image, sizeof(image));
	persistence_allowed = primary;
	audit_persistence(true);
	DEV9init();
	check(!persistence_read_opens, "DEV9 init does not probe flash before BIOS load");
	DEV9loadFlash("bios.bin");
	check(flash_read_first(0) == original, "DEV9 reads initial flash page");
	flash_program(0, program);
	check(flash_read_first(0) == program, "DEV9 reads guest-programmed flash page");
	reads_before_reset = persistence_read_opens;
	FLASHwrite32(FLASH_R_CMD, SM_CMD_RESET, 4);
	check(flash_read_first(0) == program, "guest flash reset retains programmed bytes");
	if (primary)
	{
		check(persistence_read_opens == reads_before_reset + 1,
			"primary guest reset reloads the session BIOS sidecar");
		f = fopen("bios.flash", "rb");
		check(f && fread(&saved, sizeof(saved), 1, f) == 1 && saved == program,
			"primary guest reset flushes to the session BIOS sidecar");
		if (f)
			fclose(f);
		flash_program(0, program + 1);
	}
	else
	{
		check(!persistence_attempts && persistence_read_opens == reads_before_reset,
			"transient guest reset makes no flash I/O attempt");
		flash_program(1, program + 1);
		check(flash_read_first(1) == program + 1, "flash is dirty again before teardown");
	}
	persistence_attempts = 0;
	DEV9shutdown();
	if (primary)
	{
		f = fopen("bios.flash", "rb");
		check(f && fread(&saved, sizeof(saved), 1, f) == 1 && saved == program + 1 &&
			persistence_attempts, "primary DEV9 teardown persists the programmed page");
		if (f)
			fclose(f);
		check(same_file("flash.dat", image, sizeof(image)), "legacy flash fallback stays unchanged");
	}
	else
	{
		check(!persistence_attempts, "transient DEV9 teardown makes no persistence attempt");
		check(existing ? same_file("bios.flash", image, sizeof(image)) : !path_is_valid("bios.flash"),
			"transient flash file is unchanged or absent");
		persistence_allowed = true;
		persistence_attempts = 0;
		DEV9init();
		DEV9loadFlash("bios.bin");
		check(!persistence_attempts && flash_read_first(0) == original && flash_read_first(1) == 0xffffffffu,
			"later primary boot discards transient pages without flushing them");
		DEV9shutdown();
	}
	check(same_file("stale.flash", image, sizeof(image)), "the previous BIOS sidecar stays unchanged");
	audit_persistence(false);
	persistence_allowed = true;
	leave_case();
}

static void test_flash_failed_bios(void)
{
	unsigned char image[528];

	enter_case("flash-failed-bios");
	memset(image, 0x3c, sizeof(image));
	write_file("stale.flash", image, sizeof(image));
	write_file("flash.dat", image, sizeof(image));
	audit_persistence(true);
	DEV9init();
	DEV9loadFlash(NULL);
	check(!persistence_read_opens && flash_read_first(0) == 0xffffffffu,
		"failed BIOS boot starts erased without reading a sidecar or legacy flash");
	flash_program(0, 0x12345678);
	FLASHwrite32(FLASH_R_CMD, SM_CMD_RESET, 4);
	DEV9shutdown();
	check(!persistence_read_opens && !persistence_attempts &&
		same_file("stale.flash", image, sizeof(image)) &&
		same_file("flash.dat", image, sizeof(image)),
		"failed BIOS boot cannot read or write stale flash through reset or teardown");
	audit_persistence(false);
	leave_case();
}

#ifdef __linux__
static int open_fds(void)
{
	int n = 0;
	DIR* d = opendir("/proc/self/fd");
	struct dirent* e;
	if (!d)
		return -1;
	while ((e = readdir(d)) != NULL)
		n++;
	closedir(d);
	return n;
}
#endif

int main(void)
{
	unsigned char full[64];
	int i;

	mkdir_dir("dev9eeprom_work");
	if (chdir("dev9eeprom_work") != 0)
		return 1;

	printf("no eeprom.dat\n");
	enter_case("none");
	remove("eeprom.dat");
	check(boot_word0() == BUILTIN_WORD0, "the built-in EEPROM");
	leave_case();

	printf("an empty eeprom.dat\n");
	enter_case("empty");
	write_file("eeprom.dat", full, 0);
	check(boot_word0() == BUILTIN_WORD0, "the built-in EEPROM, read whole without a fault");
	leave_case();

	printf("a short eeprom.dat\n");
	enter_case("short");
	memset(full, 0x11, sizeof(full));
	write_file("eeprom.dat", full, 10);
	check(boot_word0() == BUILTIN_WORD0, "the built-in EEPROM, read whole without a fault");
	leave_case();

#if !defined(_WIN32)
	printf("a FIFO named eeprom.dat\n");
	enter_case("fifo");
	remove("eeprom.dat");
	if (mkfifo("eeprom.dat", 0644) == 0)
		check(boot_word0() == BUILTIN_WORD0, "the built-in EEPROM, read whole without a fault");
	else
		printf("  skipped: no FIFOs here\n");
	remove("eeprom.dat");
	leave_case();
#endif

	printf("a whole eeprom.dat\n");
	enter_case("whole");
	for (i = 0; i < 64; i++)
		full[i] = (unsigned char)(0xA0 + i);
	write_file("eeprom.dat", full, sizeof(full));
	check(boot_word0() == (unsigned)(full[0] | (full[1] << 8)), "the file's EEPROM");
#ifdef __linux__
	{
		int before = open_fds();
		for (i = 0; i < 16; i++)
			boot_word0();
		check(before >= 0 && open_fds() == before, "sixteen boots leave no file or mapping open");
	}
#endif
	leave_case();

	EmuConfig.DEV9.EthEnable = true;
	test_transient_eeprom(full);
	test_flash(false, false);
	test_flash(true, false);
	test_flash(false, true);
	test_flash_failed_bios();

	if (failures)
	{
		printf("%d FAILED\n", failures);
		return 1;
	}
	printf("all passed\n");
	return 0;
}
