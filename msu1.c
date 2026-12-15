// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdio.h>
#include <string.h>

#include "fat_compat.h"
#include "msu1.h"
#include "mmc.h"
#include "spi.h"
#include "user_io.h"

// SS2 commands, shared with neptunoplus_smu1/msu1_audio_stream.sv.
enum { MSU_STATUS = 0x70, MSU_CONTROL, MSU_PCM, MSU_DATA = 0x74 };
enum { DISABLE, ENABLE, BEGIN_TRACK, READY, MISSING, END_TRACK, CONTINUE_TRACK,
       ENABLE_VIDEO, DATA_BEGIN, DATA_READY, DATA_EOF, DATA_DIRECT_ON, DATA_DIRECT_OFF,
       ENABLE_RECOVERY, DATA_COMMIT, DATA_ABORT, DATA_ERROR };
enum { TRACK_REQUEST = 1, REPEAT = 2, STREAM_OPEN = 4, FINISHED = 8,
       PLAYING = 16, TRACK_MISSING = 32 };

enum { DATA_ACTIVE = 1, DATA_WAITING = 2, DATA_AT_EOF = 4,
       DATA_CRC_ERROR = 8, DATA_IO_ERROR = 16 };

#define DATA_CHUNK 4096
#define SEEK_PREFILL 2048
#define DATA_MAP_WORDS 128
#define LEGACY_DATA_CAPACITY 16384
#define DATA_ATTEMPTS 3
#define PCM_CHUNK 1024
#define PCM_PREFILL 4096
#define PATH_SUFFIX 11 // "-65535.pcm" and NUL

extern char rom_direct_upload;

static FIL pcm, data_file;
static char data_open, data_file_live, data_started, recovery, slow_sd;
static char audio_diagnostics;
static uint8_t audio_status;
static uint16_t requested_track;
#if FF_USE_FASTSEEK
static DWORD data_linkmap[DATA_MAP_WORDS];
static DWORD data_map_cluster;
static FSIZE_t data_map_size;
#endif
static uint16_t data_generation, late_count, crc_errors, io_errors;
static uint8_t data_attempt;
static FSIZE_t data_offset;
static unsigned long data_retry_timer;
static char path[512];
static char *suffix;
static FSIZE_t loop_offset;
static unsigned long poll_timer;
static uint16_t track;
static char pcm_open, end_sent;

static void control(uint8_t command, uint16_t number)
{
	EnableFpga();
	SPI(MSU_CONTROL);
	SPI(command);
	spi16le(number);
	DisableFpga();
}

static uint16_t read16(void)
{
	uint16_t value = SPI(0);
	return value | ((uint16_t)SPI(0) << 8);
}

static uint32_t read32le(const uint8_t *bytes)
{
	return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) |
	       ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
}

static void close_pcm(void)
{
	if (pcm_open) f_close(&pcm);
	pcm_open = end_sent = 0;
}

void msu1_reset(void)
{
	close_pcm();
	if (data_file_live) f_close(&data_file);
	data_open = data_file_live = data_started = recovery = slow_sd = 0;
	late_count = crc_errors = io_errors = 0;
	audio_diagnostics = audio_status = 0;
	requested_track = 0;
#if FF_USE_FASTSEEK
	data_map_cluster = 0;
#endif
	suffix = NULL;
}

static void index_data_file(void)
{
#if FF_USE_FASTSEEK
	// Build the cluster map before uploading the ROM, outside the game's
	// seek deadline. Only this read-only MSU-1 file uses the map.
	data_linkmap[0] = DATA_MAP_WORDS;
	data_file.cltbl = data_linkmap;
	DISKLED_ON
	FRESULT result = f_lseek(&data_file, CREATE_LINKMAP);
	DISKLED_OFF
	if (result == FR_OK) {
		data_map_cluster = data_file.obj.sclust;
		data_map_size = f_size(&data_file);
	} else {
		data_file.cltbl = NULL;
		if (result != FR_NOT_ENOUGH_CORE) {
			f_close(&data_file);
			// A media error while building the index must not leave the
			// stream attached to a file handle in FatFs' aborted state.
			data_file_live = data_open = f_open(&data_file, path, FA_READ) == FR_OK;
		}
	}
#endif
}

void msu1_select_rom(const char *name)
{
	FILINFO info;

	msu1_reset();
	if (!name || !*name) {
		control(DISABLE, 0);
		return;
	}

	// Store an absolute path because the OSD can change FatFs' current directory.
	// Boot ROMs can already have an absolute path.
	if (name[0] == '/' || name[1] == ':') {
		path[0] = 0;
	} else if (f_getcwd(path, sizeof(path)) != FR_OK) {
		control(DISABLE, 0);
		return;
	}
	size_t dir = strlen(path);
	if (dir && path[dir - 1] != '/') path[dir++] = '/';
	const char *extension = strrchr(name, '.');
	size_t stem = extension ? (size_t)(extension - name) : strlen(name);
	if (dir + stem + PATH_SUFFIX > sizeof(path)) {
		control(DISABLE, 0);
		return;
	}
	memcpy(path + dir, name, stem);
	char *base_end = path + dir + stem;
	strcpy(base_end, ".msu");
	if (f_stat(path, &info) == FR_OK && !(info.fattrib & AM_DIR)) suffix = base_end;
	uint32_t features = user_io_get_core_features();
	if (suffix && info.fsize && (features & FEAT_SNES_MSU1_DATA))
		data_file_live = data_open = f_open(&data_file, path, FA_READ) == FR_OK;
	if (data_open) index_data_file();
	audio_diagnostics = !!(features & FEAT_SNES_MSU1_AUDIO_STATUS);
	recovery = data_open && (features & FEAT_SNES_MSU1_RECOVERY);
	control(recovery ? ENABLE_RECOVERY : data_open ? ENABLE_VIDEO :
	        suffix ? ENABLE : DISABLE, 0);
	poll_timer = GetTimer(0);
}

static char open_pcm(uint16_t number)
{
	UINT count;
	uint8_t header[8];

	close_pcm();
	sprintf(suffix, "-%u.pcm", (unsigned)number);
	if (f_open(&pcm, path, FA_READ) != FR_OK) return 0;
	pcm_open = 1;
	if (f_read(&pcm, header, sizeof(header), &count) != FR_OK ||
	    count != sizeof(header) || memcmp(header, "MSU1", 4) ||
	    f_size(&pcm) < 12 || (f_size(&pcm) & 3)) {
		close_pcm();
		return 0;
	}

	uint32_t loop_sample = read32le(header + 4);
	loop_offset = loop_sample < (f_size(&pcm) - 8) / 4 ?
	              (FSIZE_t)8 + (FSIZE_t)loop_sample * 4 : 8;
	return 1;
}

static char fill_pcm(unsigned bytes, char repeat)
{
	UINT filled = 0;
	UINT loop_start = bytes;

	while (filled < bytes) {
		if (f_tell(&pcm) == f_size(&pcm)) {
			if (!repeat) break;
			// A complete short loop is already in RAM. Reuse it for the
			// rest of the block without repeatedly seeking on the SD card.
			if (loop_start < filled) {
				UINT loop_bytes = filled - loop_start;
				UINT copies = (bytes - filled) / loop_bytes;
				while (copies--) {
					memcpy(sector_buffer + filled, sector_buffer + loop_start, loop_bytes);
					filled += loop_bytes;
				}
				if (filled == bytes) break;
			}
			if (f_lseek(&pcm, loop_offset) != FR_OK) return 0;
			loop_start = filled;
		}

		UINT count;
		if (f_read(&pcm, sector_buffer + filled, bytes - filled, &count) != FR_OK ||
		    !count || (count & 3))
			return 0;
		filled += count;
	}
	if (filled) {
		EnableFpga();
		SPI(MSU_PCM);
		spi_write((const char *)sector_buffer, filled);
		DisableFpga();
	}
	if (f_tell(&pcm) == f_size(&pcm) && !repeat) {
		control(END_TRACK, track);
		end_sent = 1;
	}
	return 1;
}

static void poll_audio(uint8_t flags, uint16_t number, uint16_t free_samples)
{
	if (flags & TRACK_REQUEST) {
		track = number;
		control(BEGIN_TRACK, track);
		if (open_pcm(track) && fill_pcm(PCM_PREFILL, 0)) {
			control(READY, track);
		} else {
			close_pcm();
			control(MISSING, track);
		}
		return;
	}
	if (!(flags & STREAM_OPEN) || track != number) {
		close_pcm();
		return;
	}
	if (!pcm_open) return;

	if (end_sent) {
		if (flags & FINISHED) {
			if (f_lseek(&pcm, 8) != FR_OK) goto read_error;
		} else if (!(flags & REPEAT)) {
			return;
		}
		control(CONTINUE_TRACK, track);
		end_sent = 0;
	}

	// Always request whole stereo frames. The consumer can only free more
	// space between this snapshot and the write.
	unsigned bytes = free_samples * 4u;
	unsigned chunk = data_open && bytes >= PCM_PREFILL ? PCM_PREFILL : PCM_CHUNK;
	if (bytes >= chunk && !fill_pcm(chunk, !!(flags & REPEAT)))
		goto read_error;
	return;

read_error:
	close_pcm();
	control(MISSING, track);
}


struct msu_status {
	uint8_t audio_flags, data_flags;
	uint16_t track, free_samples, generation, free_bytes, capacity, verified;
	uint32_t address;
};

static void read_status(struct msu_status *status)
{
	EnableFpga();
	SPI(MSU_STATUS);
	SPI(0); // Allow the FPGA to latch a status snapshot.
	status->audio_flags = SPI(0);
	status->track = read16();
	status->free_samples = read16();
	audio_status = status->audio_flags;
	requested_track = status->track;
	if (data_open) {
		status->data_flags = SPI(0);
		status->generation = read16();
		status->address = read16();
		status->address |= (uint32_t)read16() << 16;
		status->free_bytes = read16();
		status->capacity = LEGACY_DATA_CAPACITY;
		if (recovery) {
			status->capacity = read16();
			late_count = read16();
			status->verified = read16();
		}
	}
	DisableFpga();
}

static char position_data_file(void)
{
	if (!data_file_live) {
		strcpy(suffix, ".msu");
		data_file_live = f_open(&data_file, path, FA_READ) == FR_OK;
		if (!data_file_live) return 0;
#if FF_USE_FASTSEEK
		if (data_map_cluster && data_file.obj.sclust == data_map_cluster &&
		    f_size(&data_file) == data_map_size)
			data_file.cltbl = data_linkmap;
#endif
	}
	return data_offset >= f_size(&data_file) || f_tell(&data_file) == data_offset ||
	       (f_lseek(&data_file, data_offset) == FR_OK && f_tell(&data_file) == data_offset);
}

static void poll_data(const struct msu_status *status)
{
	const uint8_t flags = status->data_flags;
	const uint16_t generation = status->generation;
	const uint16_t free_bytes = status->free_bytes;
	char crc_failure = 0;

	if (!(flags & DATA_ACTIVE)) {
		data_started = 0;
		return;
	}
	if (flags & (DATA_AT_EOF | DATA_IO_ERROR)) return;

	if (!data_started || generation != data_generation) {
		data_generation = generation;
		data_started = 1;
		data_attempt = 0;
		data_offset = status->address;
		control(DATA_BEGIN, generation);
	}
	if (data_attempt && !CheckTimer(data_retry_timer)) return;
	if (!position_data_file()) goto retry;

	if (data_offset >= f_size(&data_file)) {
		control(DATA_EOF, generation);
		return;
	}

	FSIZE_t remain = f_size(&data_file) - data_offset;
	unsigned bytes = free_bytes < DATA_CHUNK ? free_bytes : DATA_CHUNK;
	unsigned in_sector = data_offset & 511;
	if (bytes > remain) bytes = (unsigned)remain;
	if (!(flags & DATA_WAITING) && bytes < DATA_CHUNK && remain > bytes) return;
	if (!bytes) return;

	UINT count;
	FRESULT result;
	int direct = !in_sector && bytes >= 512 && rom_direct_upload && fat_uses_mmc();
#ifdef RP2040
	// RP2040 direct reads omit the SD CRC bytes needed by recovery.
	direct = direct && !recovery;
#endif
	if (direct) {
		bytes &= ~511u;
		control(DATA_DIRECT_ON, generation);
#ifndef RP2040
		mmc_msu_stream = slow_sd ? 2 : 1;
#endif
		result = f_read(&data_file, NULL, bytes, &count);
#ifndef RP2040
		mmc_msu_stream = 0;
#endif
		control(DATA_DIRECT_OFF, generation);
		if (recovery) {
			struct msu_status captured;
			read_status(&captured);
			if (!(captured.data_flags & DATA_ACTIVE) || captured.generation != generation)
				return; // A game seek superseded this transfer.
			crc_failure = !!(captured.data_flags & DATA_CRC_ERROR);
			if (result != FR_OK || count != bytes || crc_failure || captured.verified != bytes) {
				control(DATA_ABORT, generation);
				goto retry;
			}
			control(DATA_COMMIT, generation);
		}
	} else {
		if (in_sector && bytes > 512 - in_sector) bytes = 512 - in_sector;
		result = f_read(&data_file, sector_buffer, bytes, &count);
		if (result == FR_OK && count == bytes) {
			EnableFpga();
			SPI(MSU_DATA);
			spi_write((const char *)sector_buffer, count);
			DisableFpga();
		}
	}
	if (result != FR_OK || count != bytes) {
		// The old direct protocol can already have made partial bytes visible.
		if (!recovery && direct) {
			control(DATA_EOF, generation);
			return;
		}
		goto retry;
	}
	data_offset += bytes;
	data_attempt = 0;
	if (data_offset == f_size(&data_file)) {
		control(DATA_EOF, generation);
	} else if ((flags & DATA_WAITING) && free_bytes <= status->capacity &&
	           (unsigned)(status->capacity - free_bytes) + bytes >= SEEK_PREFILL) {
		// Release the game's seek once useful data is available. The
		// remaining ring space is filled during playback.
		control(DATA_READY, generation);
	}
	return;

retry:
	if (crc_failure) {
		if (crc_errors != UINT16_MAX) ++crc_errors;
		slow_sd = 1;
	} else if (io_errors != UINT16_MAX) {
		++io_errors;
	}
	if (data_file_live) {
		f_close(&data_file);
		data_file_live = 0;
	}
	if (++data_attempt == DATA_ATTEMPTS) {
		control(recovery ? DATA_ERROR : DATA_EOF, generation);
	} else {
		if (data_attempt > 1) slow_sd = 1;
		data_retry_timer = GetTimer(0);
	}
}

char msu1_status_line(char *line)
{
	if (!suffix) return 0;
	if (recovery) {
		snprintf(line, 32, " MSU late:%u C:%u E:%u%s", (unsigned)late_count,
		         (unsigned)crc_errors, (unsigned)io_errors, slow_sd ? " slow" : "");
	} else if (audio_diagnostics) {
		const char *state = (audio_status & TRACK_REQUEST) ? "busy" :
		                    (audio_status & TRACK_MISSING) ? "missing" :
		                    (audio_status & PLAYING) ?
		                    ((audio_status & REPEAT) ? "loop" : "play") : "stop";
		snprintf(line, 32, " MSU track:%u %s", (unsigned)requested_track, state);
	} else {
		return 0;
	}
	return 1;
}

void msu1_poll(void)
{
	if (!suffix || (!data_open && !CheckTimer(poll_timer))) return;
	poll_timer = GetTimer(1);

	struct msu_status status;
	read_status(&status);
	// A game waiting on $2000 has a deadline. Outside seeks, keep PCM
	// ahead of background video reads and SD save requests.
	char seeking = data_open && (status.data_flags & DATA_WAITING);
	if (seeking) poll_data(&status);
	poll_audio(status.audio_flags, status.track, status.free_samples);
	if (data_open && !seeking) poll_data(&status);
}
