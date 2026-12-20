#include "SlippiFileWriter.h"
#include "SlippiMemory.h"
#include "alloc.h"
#include "debug.h"
#include "string.h"
#include "ff_utf8.h"
#include "net.h"

#include "Config.h"
#include "usbstorage.h"

// use common physical sector size so as to write efficiently
// and not excessively wear out the underlying flash storage
#define READ_BUF_SIZE 4096

#define THREAD_CYCLE_TIME_MS 100
#define THREAD_ERROR_TIME_MS 2000
#define LED_FLASH_TIME_MS 1000

#define FOOTER_BUFFER_LENGTH 200

static u32 SlippiHandlerThread(void *arg);

// Thread stuff
static u32 Slippi_Thread;
extern char __slippi_stack_addr, __slippi_stack_size;

// File writing stuff
extern u8 wifi_mac_address[6]; // Used to identify replays, initialized externally

// File object
FIL currentFile;

// vars for metadata generation
u32 gameStartTime = 0;

// timer for drive led
u32 driveTimer = 0;

// flag for drive led timer
bool driveTimerSet = false;

// replays LED setting
bool replaysLED;

// File name
char currentFileName[50];

extern FATFS *devices[2];

void SlippiFileWriterInit(bool led)
{
	replaysLED = led;

	currentFileName[0] = '\0';
	Slippi_Thread = do_thread_create(
		SlippiHandlerThread,
		((u32 *)&__slippi_stack_addr),
		((u32)(&__slippi_stack_size)),
		0x78);
	thread_continue(Slippi_Thread);
}

void SlippiFileWriterUpdateRegisters()
{
	if (driveTimerSet && TimerDiffMs(driveTimer) >= LED_FLASH_TIME_MS)
	{
		clear32(HW_GPIO_OUT, GPIO_SLOT_LED);
		driveTimerSet = false;
	}
}

void SlippiFileWriterShutdown()
{
	thread_cancel(Slippi_Thread, 0);
}

static void flashLED()
{
	driveTimer = read32(HW_TIMER);
	if (!driveTimerSet)
	{
		set32(HW_GPIO_OUT, GPIO_SLOT_LED);
		driveTimerSet = true;
	}
}

//we cant include time.h so hardcode what we need
struct tm
{
	int tm_sec;
	int tm_min;
	int tm_hour;
	int tm_mday;
	int tm_mon;
	int tm_year;
};
extern struct tm *gmtime(u32 *time);

static char *generateFileName()
{
	// // Add game start time
	// u8 dateTimeStrLength = sizeof "20171015T095717";
	// char *dateTimeBuf = (char *)malloc(dateTimeStrLength);
	// strftime(&dateTimeBuf[0], dateTimeStrLength, "%Y%m%dT%H%M%S", localtime(&gameStartTime));

	// std::string str(&dateTimeBuf[0]);
	// return StringFromFormat("Slippi/Game_%s.slp", str.c_str());
	struct tm *tmp = gmtime(&gameStartTime);

	_sprintf(
		&currentFileName[0], "/Slippi/Game_%02X%02X%02X%02X%02X%02X_%04d%02d%02dT%02d%02d%02d.slp",
		wifi_mac_address[0], wifi_mac_address[1], wifi_mac_address[2], wifi_mac_address[3],
		wifi_mac_address[4], wifi_mac_address[5], tmp->tm_year + 1900, tmp->tm_mon + 1,
		tmp->tm_mday, tmp->tm_hour, tmp->tm_min, tmp->tm_sec);

	return currentFileName;
}

static FRESULT writeHeader(FIL *file)
{
	u8 header[] = {'{', 'U', 3, 'r', 'a', 'w', '[', '$', 'U', '#', 'l', 0, 0, 0, 0};

	u32 wrote;
	return f_write(file, header, sizeof(header), &wrote);
}

static FRESULT completeFile(FIL *file, s32 lastFrame, u32 writtenByteCount)
{
	u8 footer[FOOTER_BUFFER_LENGTH];
	u32 writePos = 0;

	// Write opener
	u8 footerOpener[] = {'U', 8, 'm', 'e', 't', 'a', 'd', 'a', 't', 'a', '{'};
	u8 writeLen = sizeof(footerOpener);
	memcpy(&footer[writePos], footerOpener, writeLen);
	writePos += writeLen;

	// Write startAt
	// TODO: Figure out how to specify time zone
	char timeStr[] = "2011-10-08T07:07:09";
	int timeStrLen = strlen(timeStr);
	struct tm *tmp = gmtime(&gameStartTime);
	_sprintf(
		&timeStr[0], "%04d-%02d-%02dT%02d:%02d:%02d", tmp->tm_year + 1900,
		tmp->tm_mon + 1, tmp->tm_mday, tmp->tm_hour, tmp->tm_min, tmp->tm_sec);
	u8 startAtOpener[] = {'U', 7, 's', 't', 'a', 'r', 't', 'A', 't', 'S', 'U', (u8)timeStrLen};
	writeLen = sizeof(startAtOpener);
	memcpy(&footer[writePos], startAtOpener, writeLen);
	writePos += writeLen;
	writeLen = timeStrLen;
	memcpy(&footer[writePos], timeStr, writeLen);
	writePos += writeLen;

	// Write lastFrame
	u8 lastFrameOpener[] = {'U', 9, 'l', 'a', 's', 't', 'F', 'r', 'a', 'm', 'e', 'l'};
	writeLen = sizeof(lastFrameOpener);
	memcpy(&footer[writePos], lastFrameOpener, writeLen);
	writePos += writeLen;
	memcpy(&footer[writePos], &lastFrame, 4);
	writePos += 4;

	// Write console nickname
	u8 nickLen = strlen(SlippiGetConsoleNick());
	if (nickLen > 32) nickLen = 32;
	u8 consoleNickOpener[] = { 'U', 11, 'c', 'o', 'n', 's', 'o', 'l', 'e', 'N', 'i', 'c', 'k', 'S', 'U', nickLen };
	writeLen = sizeof(consoleNickOpener);
	memcpy(&footer[writePos], consoleNickOpener, writeLen);
	writePos += writeLen;
	memcpy(&footer[writePos], SlippiGetConsoleNick(), nickLen);
	writePos += nickLen;

	// Write closing
	u8 closing[] = {
		'U', 7, 'p', 'l', 'a', 'y', 'e', 'r', 's', '{', '}',
		'U', 8, 'p', 'l', 'a', 'y', 'e', 'd', 'O', 'n', 'S', 'U',
		10, 'n', 'i', 'n', 't', 'e', 'n', 'd', 'o', 'n', 't',
		'}', '}'};
	writeLen = sizeof(closing);
	memcpy(&footer[writePos], closing, writeLen);
	writePos += writeLen;

	// Write footer
	// Always seek first in case there was a previous failure with partial write
	FRESULT fRes = f_lseek(file, writtenByteCount + 15);
	if (fRes != FR_OK)
	{
		dbgprintf("Slippi: failed to seek before writing footer, errno: %d\r\n", fRes);
		return fRes;
	}

	u32 wrote;
	fRes = f_write(file, footer, writePos, &wrote);
	if (fRes != FR_OK)
	{
		dbgprintf("Slippi: failed to write footer, errno: %d\r\n", fRes);
		return fRes;
	}

	// Write length
	fRes = f_lseek(file, 11);
	if (fRes != FR_OK)
	{
		dbgprintf("Slippi: failed to seek before writing length, errno: %d\r\n", fRes);
		return fRes;
	}

	fRes = f_write(file, &writtenByteCount, 4, &wrote);
	if (fRes != FR_OK)
		dbgprintf("Slippi: failed to write length, errno: %d\r\n", fRes);
	
	return fRes;
}

static u32 SlippiHandlerThread(void *arg)
{
	dbgprintf("Slippi Thread ID: %d\r\n", thread_get_id());

	static SlpGameReader reader;
	static u8 readBuf[READ_BUF_SIZE];
	static u64 memReadPos = 0;

	u32 writtenByteCount = 0;
	driveTimer = read32(HW_TIMER);
	driveTimerSet = false;

	bool currentFileOpen = false;
	const bool use_usb = ConfigGetUseUSB() != 1;
	
	// used only for USB
	bool mounted = false;

	// make sure the folder exists for SD
	if (!use_usb)
		f_mkdir_secondary_drive("/Slippi");

	while (1)
	{
		// Cycle time, look at const definition for more info
		mdelay(THREAD_CYCLE_TIME_MS);

		if (use_usb)
		{
			if (!USBStorage_IsInserted_SlippiThread())
			{
				if (mounted)
				{
					// unmount (cannot fail so no need to check return value)
					f_mount_char(NULL, "usb:", 1);
				}

				mounted = false;
				continue;
			}
			else if (!mounted)
			{
				FRESULT mountResult = f_mount_char(devices[1], "usb:", 1);
				if (mountResult != FR_OK)
				{
					dbgprintf("Slippi: failed to mount usb, errno: %d\r\n", mountResult);
					continue;
				}

				// Create folder if it doesn't exist yet
				FRESULT mkdirResult = f_mkdir_secondary_drive("/Slippi");
				if (mkdirResult != FR_OK && mkdirResult != FR_EXIST)
				{
					dbgprintf("Slippi: failed to mkdir: /Slippi, errno: %d\r\n", mkdirResult);
					continue;
				}

				// maybe restore open file
				// this can happen when recovering from read_write_seek_error
				// or physical/electrical disconnect reconnect mid-game
				if (
					!currentFileOpen
					|| !SlippiReadPosValid(memReadPos)
					|| f_open_secondary_drive(&currentFile, currentFileName, FA_WRITE | FA_READ) != FR_OK)
				{
					// did not restore open file, ignore anything already in the buffer
					// users should not expect to record a game if the usb drive is
					// first inserted after game start.
					memReadPos = SlippiRestoreReadPos();
					currentFileOpen = false;
				}

				mounted = true;
				if (replaysLED)
					flashLED();
			}
			if (!mounted)
				continue;
		}

		while (1)
		{
			// Read from memory and write to file
			SlpMemError err = SlippiMemoryRead(&reader, readBuf, READ_BUF_SIZE, memReadPos);
			if (err)
			{
				// all possible errors render the current file incompletable, so let's jump ahead
				memReadPos = SlippiRestoreReadPos();
				if (currentFileOpen)
				{
					// just best effort close as the file is unusable
					f_close(&currentFile);
					currentFileOpen = false;
				}
				break;
			}

			if (reader.lastReadResult.bytesAvailable == 0)
			{
				// not in game or paused
				// flash if not in game or in game and writing current game
				if (replaysLED && (!SlippiInGame() || currentFileOpen))
					flashLED();
				break;
			}

			// only write if we have enough data or it's the end of the game
			bool needToEndGame = currentFileOpen && reader.lastReadResult.isGameEnd;
			if (reader.lastReadResult.bytesAvailable < READ_BUF_SIZE && !needToEndGame)
			{
				// waiting for more data to arrive
				// flash if writing current game
				if (replaysLED && currentFileOpen)
					flashLED();
				break;
			}

			// data includes a game start event: set up a new file then write as
			// normal because we at least have the SLP_CMD_RECEIVE_COMMANDS payload
			if (reader.lastReadResult.isNewGame)
			{
				if (currentFileOpen)
				{
					// we can reach this if the last new game event opened the file but
					// failed write or we missed a game end event somehow
					// so just best effort close as we're opening a new file anyway
					f_close(&currentFile);
					currentFileOpen = false;
				}

				gameStartTime = GetCurrentTime();
				char *fileName = generateFileName();
				// Maybe can remove FA_READ since network thread doesn't share &currentFile
				FRESULT fileOpenResult = f_open_secondary_drive(&currentFile, fileName, FA_CREATE_ALWAYS | FA_WRITE | FA_READ);
				if (fileOpenResult != FR_OK)
				{
					// we have no progress to restore and no open file to close
					// (we will open a new file next time)
					dbgprintf("Slippi: failed to open file: %s, errno: %d\r\n", fileName, fileOpenResult);
					break;
				}
				
				FRESULT writeHeaderResult = writeHeader(&currentFile);
				if (writeHeaderResult != FR_OK)
				{
					// we have no progress to restore so just best effort close
					// (we will open a new file next time)
					f_close(&currentFile);
					dbgprintf("Slippi: failed to write header, errno: %d\r\n", writeHeaderResult);
					break;
				}

				currentFileOpen = true;
				writtenByteCount = 0;
				dbgprintf("File created\r\n");
			}

			if (!currentFileOpen)
			{
				// we can reach this state if we SlippiRestoreReadPos into 
				// the middle of a game due to usb insertion or SlpMemError
				// skip over and don't write anything until we see the start of a new game
				// also don't flashLED so the user knows we're not recording yet
				memReadPos += reader.lastReadResult.bytesRead;
				continue;
			}

			// Always seek first in case there was a previous failure with partial write
			FRESULT seekResult = f_lseek(&currentFile, writtenByteCount + 15);
			if (seekResult != FR_OK)
			{
				dbgprintf("Slippi: failed to seek before writing data, errno: %d\r\n", seekResult);
				goto read_write_seek_error;
			}

			UINT wrote;
			FRESULT writeResult = f_write(&currentFile, readBuf, reader.lastReadResult.bytesRead, &wrote);
			if (writeResult != FR_OK)
			{
				dbgprintf("Slippi: failed to write data, errno: %d\r\n", writeResult);
				goto read_write_seek_error;
			}

			if (reader.lastReadResult.isGameEnd)
			{
				FRESULT completeResult =
					completeFile(&currentFile, reader.metadata.lastFrame, writtenByteCount + wrote);
				if (completeResult != FR_OK)
				{
					// error is logged in completeFile
					goto read_write_seek_error;
				}

				FRESULT closeResult = f_close(&currentFile);
				if (closeResult != FR_OK)
				{
					// close errors don't latch so we are free to retry
					dbgprintf("Slippi: failed to close completed file, errno: %d\r\n", closeResult);
					break;
				}
				currentFileOpen = false;
				dbgprintf("File completed\r\n");
			}
			else
			{
				FRESULT syncResult = f_sync(&currentFile);
				if (syncResult != FR_OK)
				{
					// sync errors don't latch so we are free to retry
					dbgprintf("Slippi: failed to sync, errno: %d\r\n", syncResult);
					break;
				}
			}

			// only move on from this position after successful sync/close
			memReadPos += wrote;
			writtenByteCount += wrote;

			// break on short write, this means the drive is full
			if (wrote < reader.lastReadResult.bytesRead)
				break;

			if (replaysLED)
				flashLED();
		}
		continue;

// f_read, f_write, and f_lseek latch any disk error and we need to re-open the
// file to retry
read_write_seek_error:

		// best effort, this may also fail since there was already an error
		f_close(&currentFile);

		// file re-open attempt happens on mount so trigger re-mount
		mounted = false;

		// must leave currentFileOpen true to trigger re-open attempt
	}

	return 0;
}
