#ifndef _exteplayer3_misc_
#define _exteplayer3_misc_

#include <dirent.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <unistd.h>
#include <stdint.h>

/* some useful things needed by many files ... */

/* ***************************** */
/* Types                         */
/* ***************************** */

typedef struct BitPacker_s
{
    uint8_t   *Ptr;                                    /* write pointer */
    uint32_t   BitBuffer;                              /* bitreader shifter */
    int32_t    Remaining;                              /* number of remaining in the shifter */
} BitPacker_t;

typedef enum {
    STB_UNKNOWN,
    STB_DREAMBOX,
    STB_VUPLUS,
    STB_HISILICON,
    STB_OTHER=999,
} stb_type_t;

/* Reicht als Parametertyp (Pointer, keine Dereferenzierung hier) auch wenn
 * common.h an dieser Stelle noch nicht eingebunden ist. */
typedef struct Context_s Context_t;

/* ***************************** */
/* Makros/Constants              */
/* ***************************** */
#define INVALID_PTS_VALUE                       0x200000000ull

/* ***************************** */
/* Prototypes                    */
/* ***************************** */
void PutBits(BitPacker_t * ld, uint32_t code, uint32_t length);
void FlushBits(BitPacker_t * ld);
int8_t PlaybackDieNow(int8_t val);
stb_type_t GetSTBType();

/* Vereinheitlichter Stempel fuer "nach diesem Seek/Switch veraltete Pakete
 * verwerfen" (skyjet18 5462818): context->playback->stamp war bisher ein
 * void*, den PlaybackSeek() per eigenem lokalen Zaehler und
 * container_ffmpeg_switch_audio() per direkter Pointer-Arithmetik unabhaengig
 * voneinander erhoeht haben - beide Stellen jetzt ueber PlaybackStampNew() auf
 * EINEN gemeinsamen atomaren Zaehler umgestellt, PlaybackStampGet()/-Set()
 * fuer alle lesenden/schreibenden Zugriffe (linuxdvb_buffering.c, Playback-
 * Stop, container_ffmpeg_seek()). */
uint32_t PlaybackStampGet(Context_t *context);
void PlaybackStampSet(Context_t *context, uint32_t value);
uint32_t PlaybackStampNew(Context_t *context);

/* Live-Kanalzahl der laufenden Audiospur aus Bitstream-Headern (AC-3/E-AC-3/
 * ADTS) oder dekodierten PCM-Frames (skyjet18 fa1e1ce + 61472a9). */
int container_ffmpeg_audio_info_gen(void);
int container_ffmpeg_audio_live_channels(int32_t track_id);

/* ***************************** */
/* MISC Functions                */
/* ***************************** */

static inline char *getExtension(char * name)
{
    if (name) 
    {
        char *ext = strrchr(name, '.');
        if (ext)
        {
            return ext + 1;
        }
    }
    return NULL;
}

static inline uint32_t ReadUint32(uint8_t *buffer)
{
    uint32_t num = (uint32_t)buffer[0] << 24 |
                   (uint32_t)buffer[1] << 16 |
                   (uint32_t)buffer[2] << 8  |
                   (uint32_t)buffer[3];
    return num;
}

static inline uint16_t ReadUInt16(uint8_t *buffer)
{
    uint16_t num = (uint16_t)buffer[0] << 8 |
                   (uint16_t)buffer[1];
    return num;
}

#endif // _exteplayer3_misc_
