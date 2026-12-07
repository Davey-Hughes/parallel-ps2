/* A memory card's own MagicGate ID (pcsx2/MemoryCardFile.c): eight bytes
 * in <image>.id beside the card image -- a real arcade dongle's -- are what
 * FileMcd_GetMagicGateId hands the handshake for that slot. No file, or a
 * file of any other length, leaves the slot to the emulated card's ID. */

#include <stdio.h>
#include <string.h>
#include <string>
#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif
#include <libretro.h>
#include "Config.h"
#include "MemoryCardFile.h"
#include <file/file_path.h>
#include <streams/file_stream.h>
#include <vfs/vfs_implementation.h>

static void test_log(enum retro_log_level level, const char* fmt, ...) { (void)level; (void)fmt; }
extern "C" retro_log_printf_t log_cb = test_log;

static int failures;

static void check(bool ok, const char* what)
{
	printf("%s: %s\n", ok ? "ok  " : "FAIL", what);
	if (!ok)
		failures++;
}

static void put(const char* dir, const char* name, const void* data, size_t n)
{
	char path[1024];
	snprintf(path, sizeof(path), "%s/%s", dir, name);
	FILE* f = fopen(path, "wb");
	if (f)
	{
		fwrite(data, 1, n, f);
		fclose(f);
	}
}

static void open_cards(const char* dir)
{
	FileMcd_EmuClose();
	strcpy(EmuFolders.MemoryCards, dir);
	EmuConfig.Mcd[0].Enabled = true;
	strcpy(EmuConfig.Mcd[0].Filename, "dongle.ps2");
	EmuConfig.Mcd[1].Enabled = true;
	strcpy(EmuConfig.Mcd[1].Filename, "plain.ps2");
	FileMcd_EmuOpen();
}

static bool matches(const std::string& path, const u8* bytes, size_t size)
{
	FILE* f = fopen(path.c_str(), "rb");
	u8 buf[512];
	bool same = f != NULL;
	for (size_t off = 0; same && off < size;)
	{
		size_t n = size - off < sizeof(buf) ? size - off : sizeof(buf);
		same = fread(buf, 1, n, f) == n && memcmp(buf, bytes + off, n) == 0;
		off += n;
	}
	if (f)
	{
		same = same && fgetc(f) == EOF && !ferror(f);
		fclose(f);
	}
	return same;
}

static bool short_read_seen;

#ifndef _WIN32
static void test_fifo_card(const char* scratch)
{
	const std::string path = std::string(scratch) + "/fifo.ps2";
	if (mkfifo(path.c_str(), 0600) != 0)
	{
		check(false, "create memory card FIFO");
		return;
	}

	emu_config_init(&EmuConfig);
	strcpy(EmuFolders.MemoryCards, scratch);
	strcpy(EmuConfig.Mcd[0].Filename, "fifo.ps2");
	EmuConfig.Mcd[0].Enabled = true;
	EmuConfig.Mcd[1].Enabled = false;
	emu_set_persistence_allowed(false);
	alarm(5);
	FileMcd_EmuOpen();
	alarm(0);
	check(!FileMcd_IsPresent(0, 0) && !FileMcd_GetOpenPath(0, NULL),
		"FIFO is rejected without opening or mounting a card");
	FileMcd_EmuClose();
	unlink(path.c_str());
}
#endif

static int64_t RETRO_CALLCONV card_read(struct retro_vfs_file_handle* handle, void* data, uint64_t len)
{
	auto* file = reinterpret_cast<libretro_vfs_implementation_file*>(handle);
	if (!strcmp(path_basename(retro_vfs_file_get_path_impl(file)), "short.ps2"))
	{
		short_read_seen = true;
		len /= 2;
	}
	return retro_vfs_file_read_impl(file, data, len);
}

static void test_transient_card(const char* scratch, const char* mode, bool persist)
{
	static const char* const names[] = { "ps2.ps2", "ps1.ps2", "optional.ps2", "unreadable.bin" };
	static u8 ps2[2 * 8448], ps1[0x20000], optional[2 * 8448];
	u8 page[528], ps1_page[128], got[528];
	McdSizeInfo size;
	std::string dir = std::string(scratch) + "/" + mode;
	const std::string missing = dir + "/missing.ps2";
	struct retro_vfs_interface vfs = {};
	struct retro_vfs_interface_info vfs_info = {FILESTREAM_REQUIRED_VFS_VERSION, &vfs};
	printf("mcdid %s:\n", mode);
	check(path_mkdir(dir.c_str()), "create test directory");
	check(path_mkdir((dir + "/" + names[3]).c_str()), "set up a directory in place of a card file");
	memset(ps2, 0xa5, sizeof(ps2));
	memset(ps1, 0xa5, sizeof(ps1));
	memset(optional, 0xa5, sizeof(optional));
	put(dir.c_str(), names[0], ps2, sizeof(ps2));
	put(dir.c_str(), names[1], ps1, sizeof(ps1));
	put(dir.c_str(), names[2], optional, sizeof(optional));
	check(matches(dir + "/" + names[0], ps2, sizeof(ps2)) &&
		matches(dir + "/" + names[1], ps1, sizeof(ps1)) &&
		matches(dir + "/" + names[2], optional, sizeof(optional)), "seed exact card bytes");

	emu_config_init(&EmuConfig);
	strcpy(EmuFolders.MemoryCards, dir.c_str());
	EmuConfig.MultitapPort0_Enabled = true;
	for (unsigned slot = 0; slot < 4; slot++)
	{
		EmuConfig.Mcd[slot].Enabled = slot < 2 || !persist;
		strcpy(EmuConfig.Mcd[slot].Filename, names[slot]);
	}
	EmuConfig.Mcd[4].Enabled = !persist;
	strcpy(EmuConfig.Mcd[4].Filename, missing.c_str());
	if (!persist)
	{
		EmuConfig.MultitapPort1_Enabled = true;
		EmuConfig.Mcd[5].Enabled = true;
		strcpy(EmuConfig.Mcd[5].Filename, "short.ps2");
		put(dir.c_str(), "short.ps2", ps2, sizeof(ps2));
		short_read_seen = false;
		vfs.read = card_read;
		filestream_vfs_init(&vfs_info);
	}
	emu_set_persistence_allowed(persist);
	FileMcd_EmuOpen();

	int64_t disk_size;
	const char* disk_path = FileMcd_GetOpenPath(0, &disk_size);
	check(disk_path && disk_path == dir + "/" + names[0] && disk_size == sizeof(ps2),
		"existing PS2 image reports its original path and size");
	const u64 ps2_before = FileMcd_GetCRC(0, 0);
	const u64 ps1_before = FileMcd_GetCRC(1, 0);
	FileMcd_GetSizeInfo(0, 0, &size);
	check(FileMcd_IsPresent(0, 0) && size.McdSizeInSectors == 32 &&
		!FileMcd_IsPSX(0, 0) && ps2_before != 0, "PS2 presence, size and checksum");
	check(FileMcd_IsPresent(1, 0) && FileMcd_IsPSX(1, 0), "PS1 presence and type");
	memset(page, 0x3c, sizeof(page));
	check(FileMcd_EraseBlock(0, 0, 8448) && FileMcd_Read(0, 0, got, 8448, sizeof(got)) &&
		got[0] == 0xff && got[sizeof(got) - 1] == 0xff, "PS2 erase readback");
	check(FileMcd_Save(0, 0, page, 8448, sizeof(page)) &&
		FileMcd_Read(0, 0, got, 8448, sizeof(got)) && memcmp(got, page, sizeof(page)) == 0,
		"PS2 page write readback");
	/* 66 identical words cancel out; one more changed word must change CRC. */
	check(FileMcd_Save(0, 0, page, 0, 8) && FileMcd_GetCRC(0, 0) != ps2_before,
		"PS2 flash write changes running checksum");
	memset(ps1_page, 0x3c, sizeof(ps1_page));
	ps1_page[0] = 0x7e;
	check(FileMcd_Save(1, 0, ps1_page, 0, sizeof(ps1_page)) &&
		FileMcd_Read(1, 0, got, 0, sizeof(ps1_page)) &&
		memcmp(got, ps1_page, sizeof(ps1_page)) == 0 && FileMcd_GetCRC(1, 0) != ps1_before,
		"PS1 page write readback and checksum");
	const u64 ps2_after = FileMcd_GetCRC(0, 0);

	if (!persist)
	{
		FileMcd_GetSizeInfo(0, 1, &size);
		check(FileMcd_IsPresent(0, 1) && size.McdSizeInSectors == 32 &&
			FileMcd_Read(0, 1, got, 0, sizeof(got)) && got[0] == 0xa5,
			"optional multitap card is mounted");
		check(FileMcd_EraseBlock(0, 1, 0) && FileMcd_Save(0, 1, page, 0, sizeof(page)) &&
			FileMcd_Read(0, 1, got, 0, sizeof(got)) && memcmp(got, page, sizeof(page)) == 0,
			"optional multitap card changes in RAM");
		check(!FileMcd_IsPresent(0, 2) && !FileMcd_GetCRC(0, 2),
			"a directory is not mounted as a blank card");
		check(short_read_seen && !FileMcd_IsPresent(1, 1) && !FileMcd_GetCRC(1, 1) &&
			matches(dir + "/short.ps2", ps2, sizeof(ps2)),
			"a short read is rejected without touching the file");
		check(!FileMcd_GetOpenPath(4, NULL) && !FileMcd_GetOpenPath(5, NULL),
			"missing and failed-read cards have no disk path");
		FileMcd_GetSizeInfo(0, 3, &size);
		check(FileMcd_IsPresent(0, 3) && size.McdSizeInSectors == 0x4000 &&
			FileMcd_Read(0, 3, got, 0, sizeof(got)) && got[0] == 0xff &&
			FileMcd_Save(0, 3, page, 0, sizeof(page)) &&
			FileMcd_Read(0, 3, got, 0, sizeof(got)) && memcmp(got, page, sizeof(page)) == 0,
			"missing configured image gets a writable blank card in RAM");
	}
	FileMcd_EmuClose();
	check(!FileMcd_GetOpenPath(0, NULL), "mounted pathname is cleared at close");
	vfs_info.iface = NULL;
	filestream_vfs_init(&vfs_info);
	if (persist)
	{
		memset(ps2 + 8448, 0xff, 8448);
		memcpy(ps2 + 8448, page, sizeof(page));
		memset(ps2, 0x24, 8);
		memcpy(ps2 + 528, &ps2_after, sizeof(ps2_after));
		memcpy(ps1, ps1_page, sizeof(ps1_page));
	}
	check(matches(dir + "/" + names[0], ps2, sizeof(ps2)), "PS2 file and checksum after close");
	check(matches(dir + "/" + names[1], ps1, sizeof(ps1)), "PS1 file after close");
	check(matches(dir + "/" + names[2], optional, sizeof(optional)), "optional multitap file after close");
	check(!path_is_valid((missing + ".tmp").c_str()) && !path_is_valid(missing.c_str()),
		"no temp or missing primary path after close");
	check(!FileMcd_IsPresent(0, 0) && !FileMcd_IsPresent(0, 3) &&
		!FileMcd_GetCRC(0, 0), "close releases card presence and checksum");
}

static void test_arcade_card(const char* dir, const u8* id, bool persist)
{
	static u8 card[32 * 512];
	u8 page[528], got[528];
	const std::string path = std::string(dir) + "/card.bin";
	const std::string id_path = std::string(dir) + "/key.dat";

	check(path_mkdir(dir), "create arcade fixture directory");
	memset(card, 0xa5, sizeof(card));
	put(dir, "card.bin", card, sizeof(card));
	put(dir, "key.dat", id, 8);
	emu_config_init(&EmuConfig);
	strcpy(EmuFolders.MemoryCards, "/nonexistent");
	strcpy(EmuConfig.Mcd[0].Filename, path.c_str());
	EmuConfig.Mcd[1].Enabled = false;
	FileMcd_SetIdPath(0, id_path.c_str());
	emu_set_persistence_allowed(persist);
	FileMcd_EmuOpen();
	int64_t disk_size;
	const char* disk_path = FileMcd_GetOpenPath(0, &disk_size);
	check(disk_path && disk_path == path && disk_size == sizeof(card),
		"ECC-less image reports the original disk size, not the raw page size");
	const u8* mg = FileMcd_GetMagicGateId(0, 0);
	check(FileMcd_IsPresent(0, 0) && mg && memcmp(mg, id, 8) == 0,
		"absolute arcade slot 1 path and named ID are mounted");
	check(path_is_valid((path + "x").c_str()) == persist, "only legacy opens a working .binx");
	check(FileMcd_Read(0, 0, got, 0, sizeof(got)) &&
		got[0] == 0xa5 && got[511] == 0xa5 && got[512] == 0x77 &&
		got[513] == 0x7f && got[514] == 0x7f && got[527] == 0,
		"ECC-less input is read with encoded spare bytes");
	memset(page, 0x3c, sizeof(page));
	check(FileMcd_EraseBlock(0, 0, 0) && FileMcd_Save(0, 0, page, 0, sizeof(page)) &&
		FileMcd_Read(0, 0, got, 0, sizeof(got)) && memcmp(got, page, sizeof(page)) == 0,
		"arcade card erase/write/readback");
	const u64 checksum = FileMcd_GetCRC(0, 0);
	FileMcd_EmuClose();
	if (persist)
	{
		memset(card, 0xff, 16 * 512);
		memcpy(card, page, 512);
		memcpy(card + 512, &checksum, sizeof(checksum));
	}
	check(matches(path, card, sizeof(card)), persist ?
		"legacy .bin round-trip persists the guest page" : "transient arcade .bin is unchanged");
	check(!path_is_valid((path + "x").c_str()) && !path_is_valid((path + "x.tmp").c_str()),
		"no arcade staging or temp after close");
	if (persist)
	{
		FileMcd_EmuOpen();
		check(FileMcd_Read(0, 0, got, 0, 512) && memcmp(got, page, 512) == 0,
			"legacy .bin remount reads the persisted guest page");
		FileMcd_EmuClose();
	}
	FileMcd_SetIdPath(0, NULL);
}

int main(int argc, char** argv)
{
	static const u8 id[8] = {0x31, 0x9a, 0x05, 0xc7, 0x4e, 0x12, 0xb8, 0x60};
	static u8 card[0x20000];
	const char* dir = argc > 1 ? argv[1] : ".";
	const u8* got;

	/* EmuConfig is C: its defaults are set, as retro_init sets them. */
	emu_config_init(&EmuConfig);
	memset(card, 0xff, sizeof(card));
	put(dir, "dongle.ps2", card, sizeof(card));
	put(dir, "plain.ps2", card, sizeof(card));
	put(dir, "dongle.id", id, sizeof(id));

	open_cards(dir);
	got = FileMcd_GetMagicGateId(0, 0);
	check(got && memcmp(got, id, 8) == 0, "dongle.id beside dongle.ps2 is slot 0's MagicGate ID");
	check(FileMcd_GetMagicGateId(1, 0) == NULL, "a card with no .id file has none of its own");

	put(dir, "dongle.id", id, 7);
	open_cards(dir);
	check(FileMcd_GetMagicGateId(0, 0) == NULL, "a .id file of 7 bytes is ignored");

	FileMcd_EmuClose();
	test_transient_card(dir, "non-primary", false);
	test_transient_card(dir, "primary", true);
	test_arcade_card((std::string(dir) + "/arcade-transient").c_str(), id, false);
	test_arcade_card((std::string(dir) + "/arcade-legacy").c_str(), id, true);
#ifndef _WIN32
	test_fifo_card(dir);
#endif
	printf(failures ? "mcdid: %d failure(s)\n" : "mcdid: ok\n", failures);
	return failures != 0;
}
