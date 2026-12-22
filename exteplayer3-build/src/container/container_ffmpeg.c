/*
 * Container handling for all stream's handled by ffmpeg
 * konfetti 2010; based on code from crow
 *
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA 02111-1307 USA
 *
 */

 /* Support Large File */
#define _FILE_OFFSET_BITS 64

/* ***************************** */
/* Includes                      */
/* ***************************** */
#include "debug.h"

#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <fcntl.h>
#include <unistd.h>
#include <memory.h>
#include <string.h>
#include <ctype.h>

#include <sys/stat.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/poll.h>
#include <pthread.h>
#include <sys/prctl.h>
#include <stdint.h>
#include <signal.h>

#include <libavutil/avutil.h>
#include <libavutil/audio_fifo.h>
#include <libavutil/time.h>
#include <libavformat/avformat.h>
#include <libswresample/swresample.h>
#include <libavutil/opt.h>
//#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(59, 0, 100)
#include <libavcodec/bsf.h>
#include <libavcodec/avcodec.h>
//#endif

#include <ffmpeg/mpeg4audio.h>

#include "common.h"
#include "misc.h"
#include "debug.h"
#include "aac.h"
#include "pcm.h"
#include "ffmpeg_metadata.h"

/* ***************************** */
/* Makros/Constants              */
/* ***************************** */

#define HAVE_CH_LAYOUT (LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(59, 0, 100))

/* Some STB with old kernels have problem with default 
 * read/write functions in ffmpeg which use open/read
 * due to this we set own which use fopen/fread from
 * std library.
 */
#define USE_CUSTOM_IO

/* Error Constants */
#define cERR_CONTAINER_FFMPEG_NO_ERROR        0
#define cERR_CONTAINER_FFMPEG_INIT           -1
#define cERR_CONTAINER_FFMPEG_NOT_SUPPORTED  -2
#define cERR_CONTAINER_FFMPEG_INVALID_FILE   -3
#define cERR_CONTAINER_FFMPEG_RUNNING        -4
#define cERR_CONTAINER_FFMPEG_NOMEM          -5
#define cERR_CONTAINER_FFMPEG_OPEN           -6
#define cERR_CONTAINER_FFMPEG_STREAM         -7
#define cERR_CONTAINER_FFMPEG_NULL           -8
#define cERR_CONTAINER_FFMPEG_ERR            -9
#define cERR_CONTAINER_FFMPEG_END_OF_FILE    -10

#define IPTV_AV_CONTEXT_MAX_NUM 2

#define DEFAULT_HTTP_USER_AGENT "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/150.0.0.0 Safari/537.36"
/* ***************************** */
/* Types                         */
/* ***************************** */
typedef enum {RTMP_NATIVE, RTMP_LIBRTMP, RTMP_NONE} eRTMPProtoImplType;

/* ***************************** */
/* Varaibles                     */
/* ***************************** */

static pthread_rwlock_t mutex = PTHREAD_RWLOCK_INITIALIZER;
static pthread_mutex_t seek_mutex = PTHREAD_MUTEX_INITIALIZER;

static pthread_t PlayThread;
/* 1 vom pthread_create() des Play-Threads bis er es als letzte Anweisung
 * loescht. container_ffmpeg_stop() wartet auf 0 und schliesst/gibt danach
 * frei, was der Thread benutzt hat: das Loeschen ist ein Release-Store, jede
 * Pruefung ein Acquire-Load, damit wer 0 sieht auch alles sieht, was der
 * Thread davor geschrieben hat (ein reiner int garantiert das auf ARM/MIPS
 * nicht). */
static int32_t hasPlayThreadStarted = 0;

static inline int32_t PlayThreadRunning(void)
{
    return __atomic_load_n(&hasPlayThreadStarted, __ATOMIC_ACQUIRE);
}

static inline void PlayThreadSetRunning(int32_t running)
{
    __atomic_store_n(&hasPlayThreadStarted, running, __ATOMIC_RELEASE);
}

static AVFormatContext *avContextTab[IPTV_AV_CONTEXT_MAX_NUM] = {NULL, NULL};
static int32_t use_custom_io[IPTV_AV_CONTEXT_MAX_NUM] = {0, 0};
static AVDictionary *g_avio_opts = NULL;

static uint8_t isContainerRunning = 0;

/* latestPts gehoert dem Play-Thread (und dem Open davor). Die Positions-
 * abfrage und der Seek von main() lesen latestPtsShared, der Play-Thread
 * veroeffentlicht sie nach jeder Aenderung (latest_pts_publish()): ein
 * 64-Bit-Load/Store ist auf ARM/MIPS32 je zwei 32-Bit-Zugriffe, ein reiner
 * Read vom anderen Thread koennte eine Haelfte alt und eine Haelfte neu
 * lesen (bis zu 13h Positionssprung bei einer Abfrage). Mutex statt Atomic,
 * da ein lockfreies 64-Bit-Atomic auf MIPS32/GCC 4.9 fehlt. */
static int64_t latestPts = 0;
static int64_t latestPtsShared = 0;
static pthread_mutex_t latestPtsMutex = PTHREAD_MUTEX_INITIALIZER;

static void latest_pts_publish(void)
{
    pthread_mutex_lock(&latestPtsMutex);
    latestPtsShared = latestPts;
    pthread_mutex_unlock(&latestPtsMutex);
}

static int64_t latest_pts_read(void)
{
    int64_t pts;
    pthread_mutex_lock(&latestPtsMutex);
    pts = latestPtsShared;
    pthread_mutex_unlock(&latestPtsMutex);
    return pts;
}

static int32_t restart_audio_resampling = 0;

static int64_t g_seek_target_seconds = 0;
static bool g_do_seek_target_seconds = false;
#ifdef HAVE_KEYFRAME_TRICK
/* Keyframe-Trick-Play (portiert aus skyjet18/exteplayer3 609abeb + 935cd02,
 * ohne clock_gettime() wegen Time64-ABI auf VTi 15: nutzt av_gettime_relative()). */
static bool seekWaitVideoKey = false;
static int64_t seekVideoKeyPts = INVALID_PTS_VALUE;
static int32_t seekVideoSkipped = 0;

#define TRICK_STEP_90K 27000
static int32_t trickSpeed = 0;              /* >1 forwards, <0 backwards, 0 off */
static bool trickStep = false;              /* the seek to the next keyframe is due */
static int64_t trickAnchorPts = INVALID_PTS_VALUE;  /* stream PTS at the start */
static int64_t trickBasePts = INVALID_PTS_VALUE;    /* output PTS at the start */
static int64_t trickOutPts = INVALID_PTS_VALUE;     /* output PTS of the last keyframe */
static int64_t trickKeyPts = INVALID_PTS_VALUE;     /* stream PTS of the last keyframe */
static int64_t trickDueUs = 0;              /* the last keyframe is on screen then (monotonic us) */
static int64_t trickStartUs = 0;            /* trick start time (monotonic us) */
static int32_t trickMiss = 0;               /* the step is doubled so often (a GOP longer than it) */
static int32_t trickMissRun = 0;            /* seeks in a row that found no keyframe beyond the last one */
static int64_t trickReadOnPts = INVALID_PTS_VALUE;  /* forwards: keyframes before it are read over */
static int64_t trickKeyPos = -1;            /* byte position of the last keyframe */
static bool trickUseBytes = false;          /* MPEG-TS/PS: steps by bytes, see the seek */
static bool trickFirst = false;
static bool trickSought = false;
static int trickCmdWaiting = 0;
static bool trickHold = false;
static int64_t trickHoldUs = 0;
#define TRICK_FAKE_SHORT_US (10 * AV_TIME_BASE)
static bool trickHttp = false;              /* progressive http(s): the steps are checked */
static int64_t trickCheckUs = AV_NOPTS_VALUE;   /* the target of the step to check, from the start */
static int64_t trickCheckKeyUs = AV_NOPTS_VALUE; /* the keyframe it went from, none: not known */
static int64_t trickKeyPosPts = INVALID_PTS_VALUE;

static inline int64_t trick_pts_diff(int64_t a, int64_t b)
{
    const int64_t wrap = INT64_C(1) << 33;
    return (int64_t)(((uint64_t)a - (uint64_t)b + (wrap / 2)) & (wrap - 1)) - (wrap / 2);
}

#define READ_KEY_MAX 256
static int64_t readKeyPts[READ_KEY_MAX];
static int64_t readKeyPos[READ_KEY_MAX];
static int readKeyCount = 0;
static int readKeyNext = 0;

static void read_key_add(int64_t pts, int64_t pos)
{
    readKeyPts[readKeyNext] = pts;
    readKeyPos[readKeyNext] = pos;
    readKeyNext = (readKeyNext + 1) % READ_KEY_MAX;
    if (readKeyCount < READ_KEY_MAX)
        readKeyCount++;
}

/* the last keyframe read at or before pts (at most 60 s before it), its
 * byte position; -1: none */
static int64_t read_key_find(int64_t pts, int64_t *keyPts)
{
    int64_t best = -1, bestDiff = 60 * 90000LL + 1;
    int i;
    for (i = 0; i < readKeyCount; i++)
    {
        int64_t diff = trick_pts_diff(pts, readKeyPts[i]);
        if (diff >= 0 && diff < bestDiff)
        {
            bestDiff = diff;
            best = readKeyPos[i];
            *keyPts = readKeyPts[i];
        }
    }
    return best;
}

static int64_t trickCheckStepUs = 0;        /* its length, signed */
static bool trickUnwindable = false;
void (*ffmpeg_trick_lost_cb)(void) = NULL;

#define TRICK_SHOWN_MAX 64
static pthread_mutex_t trickShownMutex = PTHREAD_MUTEX_INITIALIZER;
static int64_t trickShownOut[TRICK_SHOWN_MAX];
static int64_t trickShownKey[TRICK_SHOWN_MAX];
static int64_t trickShownPos[TRICK_SHOWN_MAX];
static int trickShownCount = 0;
static int trickShownNext = 0;
static int64_t trickShownFirst = INVALID_PTS_VALUE;
static int64_t trickShownFirstPos = -1;
static int64_t trickShownFirstPosPts = INVALID_PTS_VALUE;

static void trick_shown_reset(int64_t anchor, int64_t pos, int64_t posPts)
{
    pthread_mutex_lock(&trickShownMutex);
    trickShownCount = trickShownNext = 0;
    trickShownFirst = anchor;
    trickShownFirstPos = pos;
    trickShownFirstPosPts = posPts;
    pthread_mutex_unlock(&trickShownMutex);
}

static void trick_shown_add(int64_t out, int64_t key, int64_t pos)
{
    pthread_mutex_lock(&trickShownMutex);
    trickShownOut[trickShownNext] = out;
    trickShownKey[trickShownNext] = key;
    trickShownPos[trickShownNext] = pos;
    trickShownNext = (trickShownNext + 1) % TRICK_SHOWN_MAX;
    if (trickShownCount < TRICK_SHOWN_MAX)
        trickShownCount++;
    pthread_mutex_unlock(&trickShownMutex);
}

static int64_t trick_shown_key(int64_t screen, int64_t *pos, int64_t *posPts)
{
    int64_t key, keyPos, keyPosPts;
    int i;
    pthread_mutex_lock(&trickShownMutex);
    key = trickShownFirst;
    keyPos = trickShownFirstPos;
    keyPosPts = trickShownFirstPosPts;
    for (i = 0; i < trickShownCount; i++)
    {
        int idx = (trickShownNext - trickShownCount + i + TRICK_SHOWN_MAX) % TRICK_SHOWN_MAX;
        if (i == 0 && trickShownCount == TRICK_SHOWN_MAX)
        {
            key = keyPosPts = trickShownKey[idx];
            keyPos = trickShownPos[idx];
        }
        if (trick_pts_diff(screen, trickShownOut[idx]) < 0)
            break;
        key = keyPosPts = trickShownKey[idx];
        keyPos = trickShownPos[idx];
    }
    pthread_mutex_unlock(&trickShownMutex);
    if (pos)
        *pos = keyPos;
    if (posPts)
        *posPts = keyPosPts;
    return key;
}

/* MPEG-TS and PS: a step can go by bytes */
static int trick_bytes_ok(const AVFormatContext *in)
{
    return in && in->pb && in->iformat && !(in->iformat->flags & AVFMT_NO_BYTE_SEEK) && in->iformat->name &&
           (!strcmp(in->iformat->name, "mpegts") || !strcmp(in->iformat->name, "mpeg"));
}

static int url_is_http(const char *url)
{
    const char *p;
    if (!url || strncmp(url, "http", 4) != 0)
        return 0;
    p = url + 4;
    if (*p == 's')
        p++;
    return p[0] == ':' && p[1] == '/' && p[2] == '/';
}

/* a progressive http(s) input: not HLS or DASH, which seek by segments */
static int trick_http_input(const AVFormatContext *in)
{
    return in && in->iformat && in->iformat->name && url_is_http(in->url) &&
           strcmp(in->iformat->name, "hls") && strcmp(in->iformat->name, "dash");
}

static int trick_landing(int64_t t_us)
{
    int64_t want = trickCheckUs;

    trickCheckUs = AV_NOPTS_VALUE;
    if (want < TRICK_FAKE_SHORT_US)
        return 0;
    if (trickCheckStepUs > 0)
        return t_us < trickCheckKeyUs - 2 * AV_TIME_BASE || t_us < want - TRICK_FAKE_SHORT_US;
    return t_us < want + trickCheckStepUs - TRICK_FAKE_SHORT_US;
}
#endif

/* Fake-Range-Schutz fuer normale progressive HTTP(S)-Seeks (skyjet18 49725bc):
 * liefert ein Server trotz 206 Partial Content Daten vor dem angeforderten
 * Bereich (z.B. ab Minutenanfang), werden Pakete bis zum Ziel-Keyframe
 * uebersprungen. */
#define FAKE_RANGE_MIN_TARGET_US (10 * AV_TIME_BASE)
#define FAKE_RANGE_START_US      (3 * AV_TIME_BASE)
#define FAKE_RANGE_SHORT_US      (10 * AV_TIME_BASE)

typedef struct
{
    int64_t checkUs;
    int64_t skipUntilUs;
    int     skipWaitKey;
} FakeRange_t;

static FakeRange_t fakeRange;

static void fake_range_reset(FakeRange_t *f)
{
    f->checkUs = f->skipUntilUs = AV_NOPTS_VALUE;
    f->skipWaitKey = 0;
}

static int fake_range_input(const AVFormatContext *av)
{
    const char *p;
    if (!av || !av->url || !av->iformat || !av->iformat->name)
        return 0;
    if (strncmp(av->url, "http", 4) != 0)
        return 0;
    p = av->url + 4;
    if (*p == 's')
        p++;
    if (p[0] != ':' || p[1] != '/' || p[2] != '/')
        return 0;
    return strcmp(av->iformat->name, "hls") && strcmp(av->iformat->name, "dash");
}

static void fake_range_seek(FakeRange_t *f, int64_t target_us, int checked_input)
{
    fake_range_reset(f);
    if (checked_input && target_us >= FAKE_RANGE_MIN_TARGET_US)
        f->checkUs = target_us;
}

static int fake_range_packet(FakeRange_t *f, int64_t t_us,
                             int have_video, int is_video, int is_key)
{
    if (t_us == AV_NOPTS_VALUE)
        return f->skipUntilUs != AV_NOPTS_VALUE;
    if (f->checkUs != AV_NOPTS_VALUE)
    {
        int fromStart = t_us < FAKE_RANGE_START_US;

        if (fromStart || t_us < f->checkUs - FAKE_RANGE_SHORT_US)
        {
            ffmpeg_err("seek to %"PRId64" us landed at %"PRId64" us: the server sent "
                       "data before the range, reads on to the target%s\n",
                       f->checkUs, t_us, fromStart ? " from byte 0" : "");
            f->skipUntilUs = f->checkUs;
            f->skipWaitKey = 1;
        }
        f->checkUs = AV_NOPTS_VALUE;
        if (fromStart)
            return 2;
    }
    if (f->skipUntilUs == AV_NOPTS_VALUE)
        return 0;
    if (t_us < f->skipUntilUs)
        return 1;
    if (f->skipWaitKey && have_video && (!is_video || !is_key))
        return 1;
    ffmpeg_printf(10, "read on to %"PRId64" us\n", t_us);
    f->skipUntilUs = AV_NOPTS_VALUE;
    f->skipWaitKey = 0;
    return 0;
}
static bool g_seek_flush_only = false; /* nur Puffer/Stamp neu, kein Seek, PTS-Zustand bleibt */
/* Relativer 0-Sekunden-Seek (interner Flush bei Ton-/Untertitelspurwechsel,
 * siehe container_ffmpeg_switch_audio()/container_ffmpeg_switch_subtitle()):
 * muss vom schnellen HTTP-MPEG-TS-Byte-Seek unten ausgenommen bleiben, sonst
 * wuerde ein reiner Spurwechsel bei VBR-Streams durch die lineare Byte-
 * Schaetzung einen kleinen, ungewollten Zeitsprung verursachen (vgl. das
 * verwandte Thema bei DASH-Live-Sendern). */
static bool g_is_zero_seek = false;
static bool g_seek_after = false;
static void *g_stamp;

/* HLS-Stream startet mit einem stummen Video-Only-Segment (typisch bei
 * Server-Side-Ad-Insertion-Werbeuebergaengen): 1 bis zum ersten Audiopaket im Play-Thread
 * (siehe FFMPEGThread()), dann wird der Audio-Output nachtraeglich geoeffnet
 * und gestartet, statt dauerhaft stumm zu bleiben (skyjet18 2736be2). Nur
 * beim Open (container_ffmpeg_init()) und im Play-Thread selbst genutzt. */
static int g_hls_await_audio = 0;

/* ***************************** */
/* Prototypes                    */
/* ***************************** */
static int32_t container_ffmpeg_seek_bytes(off_t pos);
static int32_t container_ffmpeg_seek(Context_t *context, int64_t sec, uint8_t absolute);
static int32_t container_ffmpeg_get_length(Context_t *context, int64_t *length);
static int64_t calcPts(AVStream *stream, int64_t pts);
static int64_t doCalcPts(const AVRational time_base, int64_t pts);
static int unprobed_stream_ended(AVStream *stream);
void LinuxDvbBuffSetStamp(void *stamp);

/* Progressive playback means that we play local file
 * but this local file can grows up, for example 
 * we start playback before download was finished 
 */
static int32_t progressive_playback = 0;
void progressive_playback_set(int32_t val)
{
    progressive_playback = val;
}

#define getMutex(...) getMutex_uni(0, ##__VA_ARGS__)
#define getMutex_wr(...) getMutex_uni(1, ##__VA_ARGS__)

static void getMutex_uni(int type, const char *filename __attribute__((unused)), const char *function __attribute__((unused)), int32_t line)
{
    ffmpeg_printf(100, "::%d requesting mutex\n", line);

    if(type == 0)
    {
        pthread_rwlock_rdlock(&mutex);
    }
    else
    {
        pthread_rwlock_wrlock(&mutex);
    }

    ffmpeg_printf(100, "::%d received mutex\n", line);
}

static void releaseMutex(const char *filename __attribute__((unused)), const const char *function __attribute__((unused)), int32_t line) 
{
    pthread_rwlock_unlock(&mutex);

    ffmpeg_printf(100, "::%d released mutex\n", line);
}

static void getSeekMutex()
{
    pthread_mutex_lock(&seek_mutex);
}

static void releaseSeekMutex() 
{
    pthread_mutex_unlock(&seek_mutex);
}

typedef int32_t (* Write_FN) (void  *, void *);

/* Zeitlupen-Milderung (Phase 2): rein additive Drosselung, KEINE Hardware-
 * Flush/Reset-Kommandos. Diagnose zeigte, dass der Demuxer unter
 * Netzwerklatenz weit vor der tatsaechlichen Hardware-Decoder-Position
 * (OUTPUT_PTS) herauslaufen kann (in Tests bis zu 155s), was sich als
 * "Zeitlupe" aeussert. select()-basierte Drosselung in WriteWithRetry greift
 * erst sehr spaet, weil der Hardware-Puffer offenbar grosszuegig dimensioniert
 * ist. Diese Ergaenzung bremst den Demux-Thread proaktiv, wenn der Abstand
 * zu gross wird. */
#define HLS_LATENCY_THROTTLE_THRESHOLD_90KHZ   (8 * 90000)  /* 8s Soll/Ist-Differenz */
#define HLS_LATENCY_THROTTLE_SLEEP_US          20000        /* 20ms pro betroffenem Write() */
#define HLS_LATENCY_THROTTLE_CHECK_INTERVAL_US 250000       /* PTS-Abfrage hoechstens alle 250ms */
#define HLS_LATENCY_THROTTLE_MIN_CONSECUTIVE   3            /* Entprellung gegen einzelne Ausreisser */

static int32_t Write(Write_FN WriteFun, void *context_, void *privateData, int64_t pts, uint32_t packetStamp)
{
    /* Because Write is blocking we will release mutex which protect
     * avformat structures, during write time
     */
    int32_t ret = 0;
    Context_t *context = (Context_t *)context_;
    releaseMutex(__FILE__, __FUNCTION__,__LINE__);

    static int64_t lastThrottleCheckUs = 0;
    static int throttleConsecutiveOver = 0;

    if (pts > 0 && pts != INVALID_PTS_VALUE && context && context->playback &&
        context->playback->isPlaying && !context->playback->isSeeking &&
        !context->playback->isPaused && !context->playback->isForwarding && !context->playback->BackWard)
    {
        int64_t nowUs = av_gettime();
        if (nowUs - lastThrottleCheckUs >= HLS_LATENCY_THROTTLE_CHECK_INTERVAL_US)
        {
            lastThrottleCheckUs = nowUs;
            unsigned long long int hwPts = 0;
            if (context->output && context->output->Command &&
                0 == context->output->Command(context, OUTPUT_PTS, &hwPts) && hwPts > 0)
            {
                int64_t diff = pts - (int64_t)hwPts;
                if (diff > HLS_LATENCY_THROTTLE_THRESHOLD_90KHZ)
                {
                    throttleConsecutiveOver++;
                }
                else
                {
                    throttleConsecutiveOver = 0;
                }

                if (throttleConsecutiveOver >= HLS_LATENCY_THROTTLE_MIN_CONSECUTIVE)
                {
                    usleep(HLS_LATENCY_THROTTLE_SLEEP_US);
                }
            }
        }
    }

    /* Direkt vor WriteFun() (auch nach der HLS-Drosselung oben): wurde der
     * Stempel seit dem Lesen dieses Pakets geaendert (paralleler Seek oder
     * Audio-Switch), Paket verwerfen statt auf die alte Position zu schreiben. */
    if (context && context->playback && packetStamp != PlaybackStampGet(context))
    {
        getMutex(__FILE__, __FUNCTION__,__LINE__);
        return 0;
    }

    ret = WriteFun(context, privateData);
    getMutex(__FILE__, __FUNCTION__,__LINE__);
    return ret;
}


#include "buff_ffmpeg.c"
#include "wrapped_ffmpeg.c"
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(56, 34, 100)
#include "mpeg4p2_ffmpeg.c"
#endif

#ifdef HAVE_FLV2MPEG4_CONVERTER
#include "flv2mpeg4_ffmpeg.c"
#endif

/* This is also bad solution 
 * such configuration should passed maybe 
 * via struct 
 */
static int32_t wma_software_decode = 0;
static int32_t aac_software_decode = 0;
#ifdef __sh__
static int32_t aac_latm_software_decode = 1;
#else
static int32_t aac_latm_software_decode = 0;
#endif

/* Max. erlaubte Differenz (ms) zwischen Stream- und glatt gerechneter
 * AAC-PTS, 0 = Glaettung aus. Siehe aac_pts_dejitter() weiter unten. */
static int32_t aac_pts_dejitter_ms = 60;

static int32_t ac3_software_decode = 0;
static int32_t eac3_software_decode = 0;
static int32_t dts_software_decode = 0;
static int32_t amr_software_decode = 1;
static int32_t vorbis_software_decode = 1;
static int32_t opus_software_decode = 1;

static int32_t pcm_resampling = 1;
static int32_t stereo_software_decoder = 0;
static int32_t insert_pcm_as_lpcm = 0;
static int32_t mp3_software_decode = 0;
static int32_t rtmp_proto_impl = 0; // 0 - auto, 1 - native, 2 - librtmp

static int32_t g_sel_program_id = -1;
static int32_t g_hls_quality_mode = 0; /* 0 = auto (highest bandwidth, same as 2), 1 = lowest bandwidth, 2 = highest bandwidth */
static int32_t g_hls_audio_default_only = 0; /* 1 = keep only the DEFAULT=YES audio rendition per audio group */

#ifdef HAVE_FLV2MPEG4_CONVERTER
static int32_t flv2mpeg4_converter = 1;
#else
static int32_t flv2mpeg4_converter = 0;
#endif

/* ***************************** */
/* MISC Functions                */
/* ***************************** */

static void ffmpeg_silen_callback(void *avcl, int level, const char *fmt, va_list vl)
{
    return;
}

void sel_program_id_set(const int32_t val)
{
    g_sel_program_id = val;
}

void hls_quality_mode_set(const int32_t val)
{
    g_hls_quality_mode = val;
}

void hls_audio_default_only_set(const int32_t val)
{
    g_hls_audio_default_only = val;
}

void verbose_logging_set(const int32_t val)
{
    g_verbose_logging = val;
    /* hls.c (Teil von libavformat.so) hat keinen Zugriff auf g_verbose_logging
     * (andere Shared Library), daher zusaetzlich per Umgebungsvariable an das
     * dortige, nur fuer die eigene Fehlersuche gedachte Diagnose-Logging
     * durchreichen (siehe EXTEPLAYER3_HLS_DEBUG in hls.c). */
    setenv("EXTEPLAYER3_HLS_DEBUG", val ? "1" : "0", 1);
    /* LINUXDVB_DEBUG_LEVEL bewusst NICHT an -g gekoppelt: linuxdvb_printf()
     * schreibt wie jedes *_printf aus debug.h via log_printf() direkt auf
     * stderr - exakt denselben Kanal, ueber den exteplayer3 sein JSON-
     * Steuerprotokoll (E2iSendMsg) an serviceapp sendet. Mit eingeschaltetem
     * Debug-Logging flutete LinuxDvbOpen()/LinuxDvbPlay() diesen Kanal bei
     * jedem Start mit Klartext ("v0 a1", "V V_MPEG4/ISO/AVC", ...), der sich
     * mit den JSON-Zeilen im selben read()-Puffer mischen konnte - fehlende
     * Tonspuren und Infobar beim Umschalten. Bleibt bei 0, weiterhin nur per
     * manuellem -L LINUXDVB_DEBUG_LEVEL:10 erreichbar. */
}

void wma_software_decoder_set(const int32_t val)
{
    wma_software_decode = val;
}

void aac_software_decoder_set(const int32_t val)
{
    aac_software_decode = val;
}

void aac_latm_software_decoder_set(const int32_t val)
{
    aac_latm_software_decode = val;
}

void aac_pts_dejitter_set(const int32_t val)
{
    aac_pts_dejitter_ms = val > 0 ? val : 0;
}

void ac3_software_decoder_set(const int32_t val)
{
    ac3_software_decode = val;
}

void eac3_software_decoder_set(const int32_t val)
{
    eac3_software_decode = val;
}

void dts_software_decoder_set(const int32_t val)
{
    dts_software_decode = val;
}

void amr_software_decoder_set(const int32_t val)
{
    amr_software_decode = val;
}

void vorbis_software_decoder_set(const int32_t val)
{
    vorbis_software_decode = val;
}

void opus_software_decoder_set(const int32_t val)
{
    opus_software_decode = val;
}

void stereo_software_decoder_set(const int32_t val)
{
    stereo_software_decoder = val;
}

/* Dual mono channel for software-decoded stereo PCM: 0 left, 1 stereo, 2 right. */
static volatile int32_t pcm_audio_channel = 1;

void pcm_audio_channel_set(const int32_t val)
{
    pcm_audio_channel = val;
}

/* Interleaved S16 stereo: copy left or right channel onto both channels. */
static void pcm_select_channel(int16_t *samples, int32_t frames, int32_t channel)
{
    int32_t from = 0 == channel ? 0 : 1;
    int32_t i;
    if (1 == channel || 0 > channel || 2 < channel)
        return;
    for (i = 0; i < frames; i++)
        samples[2 * i + 1 - from] = samples[2 * i + from];
}

void insert_pcm_as_lpcm_set(const int32_t val)
{
    insert_pcm_as_lpcm = val;
}

void pcm_resampling_set(const int32_t val)
{
    pcm_resampling = val;
}

void mp3_software_decoder_set(const int32_t val)
{
    mp3_software_decode = val;
}

/* PCM-Audio-Export: schreibt bereits dekodiertes PCM-Audio zusaetzlich in
 * eine feste Named Pipe, damit Drittanbieter-Plugins (z.B. Live-Untertitel
 * per Spracherkennung) live mitlesen koennen, ohne selbst eine zweite
 * Verbindung zum Stream aufzumachen oder eigene Demux-/Sync-Logik zu bauen.
 * Rein opt-in (Default aus), da echte CPU-Mehrlast durch erzwungene
 * Software-Decodierung (siehe main() in exteplayer.c). Muss die normale
 * Wiedergabe unter allen Umstaenden unbeeinflusst lassen, auch ganz ohne
 * Leser an der Pipe - daher ausschliesslich nicht-blockierende Syscalls
 * im Hot Path, kein zusaetzlicher Thread, keine Locks. */
#define PCM_AUDIO_EXPORT_FIFO_PATH "/tmp/exteplayer3_pcm_audio.fifo"
#define PCM_AUDIO_EXPORT_RECONNECT_INTERVAL_US (2 * 1000 * 1000)
#define PCM_AUDIO_EXPORT_MAGIC 0x504D4341u /* "ACMP" little-endian = "PCMA" */
#define PCM_AUDIO_EXPORT_MAX_FRAME_BYTES (64 * 1024)

static int32_t g_pcm_audio_export_enabled = 0;
static int g_pcm_audio_export_fd = -1;
static int64_t g_pcm_audio_export_last_open_attempt_us = 0;

#pragma pack(push, 1)
struct PcmAudioExportHeader
{
    uint32_t magic;
    uint32_t sample_rate;
    uint16_t channels;
    uint16_t bits_per_sample;
    uint32_t payload_len;
};
#pragma pack(pop)

void pcm_audio_export_set(const int32_t val)
{
    g_pcm_audio_export_enabled = val;

    if (val)
    {
        /* Ohne diese Absicherung wuerde ein write() auf die FIFO, sobald der
         * Leser weggeht (EPIPE), den kompletten Wiedergabeprozess per
         * Default-Signal-Disposition terminieren. Nur gesetzt, wenn das
         * Feature tatsaechlich aktiv ist - kein anderer Codepfad in diesem
         * Prozess verlaesst sich auf SIGPIPE-Default-Verhalten. */
        signal(SIGPIPE, SIG_IGN);

        if (mkfifo(PCM_AUDIO_EXPORT_FIFO_PATH, 0666) != 0 && errno != EEXIST)
        {
            RAW_DEBUG_LOG("pcm_audio_export_set: mkfifo(%s) failed: %s\n",
                           PCM_AUDIO_EXPORT_FIFO_PATH, strerror(errno));
        }
    }
}

int32_t pcm_audio_export_get(void)
{
    return g_pcm_audio_export_enabled;
}

static void pcm_audio_export_write(const uint8_t *pcm_data, uint32_t pcm_len, uint32_t sample_rate, uint16_t channels)
{
    if (!g_pcm_audio_export_enabled || pcm_len == 0)
        return;

    if (g_pcm_audio_export_fd < 0)
    {
        int64_t now = av_gettime();
        if (now - g_pcm_audio_export_last_open_attempt_us < PCM_AUDIO_EXPORT_RECONNECT_INTERVAL_US)
            return; /* kuerzlich schon erfolglos versucht, kein Syscall-Sturm ohne Leser */

        g_pcm_audio_export_last_open_attempt_us = now;
        /* O_NONBLOCK auf einer Named Pipe blockiert lt. POSIX fifo(7) nie -
         * ohne Leser schlaegt open() sofort mit ENXIO fehl. */
        g_pcm_audio_export_fd = open(PCM_AUDIO_EXPORT_FIFO_PATH, O_WRONLY | O_NONBLOCK);
        if (g_pcm_audio_export_fd < 0)
            return;
    }

    if (pcm_len > PCM_AUDIO_EXPORT_MAX_FRAME_BYTES - sizeof(struct PcmAudioExportHeader))
        return; /* Frame zu gross fuer den Scratch-Buffer, komplett verwerfen statt es mittendrin abzuschneiden */

    static uint8_t scratch[PCM_AUDIO_EXPORT_MAX_FRAME_BYTES];
    struct PcmAudioExportHeader *hdr = (struct PcmAudioExportHeader *)scratch;
    hdr->magic = PCM_AUDIO_EXPORT_MAGIC;
    hdr->sample_rate = sample_rate;
    hdr->channels = channels;
    hdr->bits_per_sample = 16;
    hdr->payload_len = pcm_len;
    memcpy(scratch + sizeof(struct PcmAudioExportHeader), pcm_data, pcm_len);

    ssize_t written = write(g_pcm_audio_export_fd, scratch, sizeof(struct PcmAudioExportHeader) + pcm_len);
    if (written < 0)
    {
        if (errno == EPIPE)
        {
            /* Leser ist weg - schliessen und sofortigen Reconnect-Versuch
             * erlauben, da sich der Zustand nachweislich geaendert hat. */
            close(g_pcm_audio_export_fd);
            g_pcm_audio_export_fd = -1;
            g_pcm_audio_export_last_open_attempt_us = 0;
        }
        /* EAGAIN/EWOULDBLOCK (Puffer voll, Leser zu langsam): Frame
         * verwerfen, kein Retry-Loop im Hot Path. */
    }
    /* Eine Teilschreibung (0 < written < Gesamtlaenge) wird akzeptiert und
     * NICHT nachgeschrieben - PCM-Frames sind oft groesser als PIPE_BUF,
     * ein zweiter write()-Call im Hot Path waere zusaetzliche Blockier-
     * Flaeche. Der Leser muss laut Dokumentation auf die naechste
     * Magic-Sequenz resynchronisieren koennen. */
}

void rtmp_proto_impl_set(const int32_t val)
{
    rtmp_proto_impl = val;
}

void flv2mpeg4_converter_set(const int32_t val)
{
    flv2mpeg4_converter = val;
}

int32_t ffmpeg_av_dict_set(const char *key, const char *value, int32_t flags)
{
    return av_dict_set(&g_avio_opts, key, value, flags);
}

static char* Codec2Encoding(int32_t codec_id, int32_t media_type, uint8_t *extradata, int extradata_size, int profile, int32_t *version)
{
    ffmpeg_printf(10, "Codec ID: %d (%.8x)\n", codec_id, codec_id);
    switch (codec_id)
    {
    case AV_CODEC_ID_MPEG1VIDEO:
        return "V_MPEG1";
    case AV_CODEC_ID_MPEG2VIDEO:
        return "V_MPEG2";
    case AV_CODEC_ID_MJPEG:
        return "V_MJPEG";
    case AV_CODEC_ID_H263:
    case AV_CODEC_ID_H263P:
    case AV_CODEC_ID_H263I:
        return "V_H263";
    case AV_CODEC_ID_FLV1:
        return flv2mpeg4_converter ? "V_MPEG4" : "V_FLV";
    case AV_CODEC_ID_VP5:
    case AV_CODEC_ID_VP6:
    case AV_CODEC_ID_VP6F:
        return "V_VP6";
    case AV_CODEC_ID_VP8:
        return "V_VP8";
#if LIBAVCODEC_VERSION_MAJOR > 54
    case AV_CODEC_ID_VP9:
        return "V_VP9";
#endif
    case AV_CODEC_ID_RV10:
    case AV_CODEC_ID_RV20:
        return "V_RV20";
    case AV_CODEC_ID_RV30:
        return "V_RV30";
    case AV_CODEC_ID_RV40:
        return "V_RV40";
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(58, 21, 100)
    case AV_CODEC_ID_AVS2:
        return "V_AVS2";
#endif
    case AV_CODEC_ID_MPEG4:
        return "V_MPEG4";
#if LIBAVCODEC_VERSION_MAJOR < 53
    case AV_CODEC_ID_XVID:
#endif
    case AV_CODEC_ID_MSMPEG4V1:
    case AV_CODEC_ID_MSMPEG4V2:
    case AV_CODEC_ID_MSMPEG4V3:
        return "V_MPEG4"; //"V_DIVX3";
    case AV_CODEC_ID_WMV1:
        *version = 1;
        return "V_WMV";
    case AV_CODEC_ID_WMV2:
        *version = 2;
        return "V_WMV";
    case AV_CODEC_ID_WMV3:
        *version = 3;
        return "V_WMV";
    case AV_CODEC_ID_VC1:
        return "V_VC1";
    case AV_CODEC_ID_H264:
#if LIBAVCODEC_VERSION_MAJOR < 54
    case AV_CODEC_ID_FFH264:
#endif
        return "V_MPEG4/ISO/AVC";
#if LIBAVCODEC_VERSION_INT > AV_VERSION_INT(55, 92, 100)
    case AV_CODEC_ID_HEVC:
    // case AV_CODEC_ID_H265:
        return "V_HEVC";
#endif
    case AV_CODEC_ID_AVS:
        return "V_AVS";
    case AV_CODEC_ID_MP2:
        return "A_MPEG/L3";
    case AV_CODEC_ID_MP3:
        return (mp3_software_decode) ? "A_IPCM" : "A_MP3";
    case AV_CODEC_ID_AAC:
        if (extradata_size >= 2) {
            MPEG4AudioConfig m4ac;
            int off;
            /* die Logzeile unten liest object_type auch wenn der Parse fehlschlaegt */
            memset(&m4ac, 0, sizeof(m4ac));
            off = avpriv_mpeg4audio_get_config(&m4ac, extradata, extradata_size * 8, 1);
            ffmpeg_printf(1,"aac [%d] off[%d]\n", m4ac.object_type, off);
            if (off < 0) {
                return "A_IPCM";
            }
            else if (m4ac.chan_config > 7) {
                /* 11-13 (6.1, 7.1): ADTS-Header hat nur 3 Bit fuer die
                 * Kanalkonfiguration und wuerde daraus 3-5 machen */
                return "A_IPCM";
            }
            else if (0 == m4ac.chan_config && STB_HISILICON != GetSTBType()) {
                // according to https://wiki.multimedia.cx/index.php/ADTS
                // "MPEG-4 Channel Configuration  - in the case of 0, the channel configuration is sent via an inband PCE"	
                // we already have AAC_LATM formatter which will include PCE
                return (aac_latm_software_decode) ? "A_IPCM" : "A_AAC_LATM";
            }
        }
        return (aac_software_decode) ? "A_IPCM" : "A_AAC";
    case AV_CODEC_ID_AAC_LATM:
        return (aac_latm_software_decode) ? "A_IPCM" : "A_AAC_LATM";
    case AV_CODEC_ID_AC3:
        return  (ac3_software_decode) ? "A_IPCM" : "A_AC3";
    case AV_CODEC_ID_EAC3:
        return  (eac3_software_decode) ? "A_IPCM" : "A_EAC3";
    case AV_CODEC_ID_DTS:
        return (dts_software_decode) ? "A_IPCM" : "A_DTS";
    case AV_CODEC_ID_WMAV1:
        return "A_IPCM";
    /* Auf VU+ lenkt der Broadcom-Treiber die WMA/Vorbis/Opus-Bypass-Codes
     * stillschweigend auf MPEG um (skyjet18 77342e7): direkt per SW-Decode
     * abspielen; source_codec behaelt den echten Codec-Namen fuer VTi. */
    case AV_CODEC_ID_WMAV2:
        return (wma_software_decode || STB_VUPLUS == GetSTBType()) ? "A_IPCM" : "A_WMA";
    case AV_CODEC_ID_WMAPRO:
        return (wma_software_decode || STB_VUPLUS == GetSTBType()) ? "A_IPCM" : "A_WMA/PRO";
    case AV_CODEC_ID_WMALOSSLESS:
        return "A_IPCM";
    case AV_CODEC_ID_TRUEHD:
    case AV_CODEC_ID_MLP:
        return "A_IPCM";
    case AV_CODEC_ID_RA_144:
        return "A_IPCM";
    case AV_CODEC_ID_RA_288:
        return "A_IPCM";
    case AV_CODEC_ID_FLAC:
        return "A_IPCM";
    case AV_CODEC_ID_PCM_S8:
    case AV_CODEC_ID_PCM_U8:
    case AV_CODEC_ID_PCM_S16LE:
    case AV_CODEC_ID_PCM_S16BE:
    case AV_CODEC_ID_PCM_U16LE:
    case AV_CODEC_ID_PCM_U16BE:
    case AV_CODEC_ID_PCM_S24LE:
    case AV_CODEC_ID_PCM_S24BE:
    case AV_CODEC_ID_PCM_U24LE:
    case AV_CODEC_ID_PCM_U24BE:
    case AV_CODEC_ID_PCM_S32LE:
    case AV_CODEC_ID_PCM_S32BE:
    case AV_CODEC_ID_PCM_U32LE:
    case AV_CODEC_ID_PCM_U32BE:
        return pcm_resampling ? "A_IPCM" : "A_PCM";
    case AV_CODEC_ID_AMR_NB:
    case AV_CODEC_ID_AMR_WB:
        return amr_software_decode ? "A_IPCM" : "A_AMR";
    case AV_CODEC_ID_VORBIS:
        return (vorbis_software_decode || STB_VUPLUS == GetSTBType()) ? "A_IPCM" : "A_VORBIS";
    case AV_CODEC_ID_OPUS :
        return (opus_software_decode || STB_VUPLUS == GetSTBType()) ? "A_IPCM" : "A_OPUS";

/* In exteplayer3 embedded text subtitle simple printed
 * to output like other data.  Maybe worth to consider is to use 
 * linux socket or pipe to put
 */

/* subtitle */
    case AV_CODEC_ID_SSA:
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(55, 3, 100)
    case AV_CODEC_ID_ASS:
#endif
        return "S_TEXT/ASS"; /* Hellmaster1024: seems to be ASS instead of SSA */
    case AV_CODEC_ID_DVD_SUBTITLE:
    case AV_CODEC_ID_DVB_TELETEXT:
//    case CODEC_ID_DVB_TELETEXT:
//        return "S_TEXT/SRT"; /* fixme */
    case AV_CODEC_ID_MOV_TEXT:
        return "S_TEXT/MOV";
    case AV_CODEC_ID_TEXT: ///< raw UTF-8 text
        return "S_TEXT/UTF-8";
    case AV_CODEC_ID_SRT:
        return "S_TEXT/SRT";
    case AV_CODEC_ID_SUBRIP:
        return "S_TEXT/SUBRIP"; 
    case AV_CODEC_ID_WEBVTT:
        return "S_TEXT/WEBVTT";
    case AV_CODEC_ID_HDMV_PGS_SUBTITLE:
        return "S_GRAPHIC/PGS";
    case AV_CODEC_ID_DVB_SUBTITLE:
        return "S_GRAPHIC/DVB";
    case AV_CODEC_ID_XSUB:
        return "S_GRAPHIC/XSUB";
    default:
        ffmpeg_err("Codec ID %d (%.8x) not found\n", codec_id, codec_id);
        // Default to injected-pcm for unhandled audio types.
        if (media_type == AVMEDIA_TYPE_AUDIO)
        {
            return "A_IPCM";
        }
        ffmpeg_err("Codec ID %d (%.8x) not found\n", codec_id, codec_id);
    }
    return NULL;
}

/* Frueher wurde hier zusaetzlich der EINMALIG beim Session-Start von FFmpeg
 * gesetzte, globale AVFormatContext->start_time abgezogen. Das normalisierte
 * zwar den allerersten Clip einer Session sauber auf ~0, verglich aber JEDEN
 * spaeteren Clip (jeder Werbespot, jeder Einspieler) fuer immer gegen diese
 * eine fremde Referenz -- ob ein Clip damit einen gueltigen oder negativen
 * (=INVALID_PTS_VALUE) Wert ergab, hing so rein davon ab, was zufaellig
 * zuerst in der Session lief, nicht vom Clip selbst (beobachtet
 * 2026-07-26: derselbe Werbespot lief fehlerfrei, wenn er zuerst kam, aber
 * blieb haengen, wenn ein anderer Clip vorher schon die Referenz gesetzt
 * hatte). Die Normalisierung passiert jetzt ausschliesslich ueber den
 * Pointer-basierten Offset-Cache (resolveAndCachePtsOffset/
 * lookupCachedPtsOffset), der jeden Stream-Pointer unabhaengig von den
 * anderen behandelt. */
static int64_t doCalcPts(const AVRational time_base, int64_t pts)
{
    if (time_base.den > 0)
    {
        pts = av_rescale(pts, (int64_t)time_base.num * 90000, time_base.den);
    }

    if (pts & 0x8000000000000000ull)
    {
        pts = INVALID_PTS_VALUE;
    }
    else
    {
        pts &= 0x01FFFFFFFFull; // PES header can handle only 33 bit PTS
    }

    return pts;
}

static int64_t calcPts(AVStream *stream, int64_t pts)
{
    if (!stream || pts == (int64_t)AV_NOPTS_VALUE)
    {
        ffmpeg_err("stream / packet null\n");
        return INVALID_PTS_VALUE;
    }

    return doCalcPts(stream->time_base, pts);
}

/* Manche Muxer stempeln AAC-Frames mit einer grob aufgeloesten Uhr, die PES-
 * PTS schwankt dann um die tatsaechliche Sample-Position (z.B. +-15ms
 * Saegezahn). Hardware-Decoder machen TSM pro PES und reagieren auf solche
 * Spruenge mit Luecken/Verwuerfen, hoerbar als periodisches Stottern.
 * Dagegen wird die PTS der AAC-Frames aus der Anzahl bereits eingespeister
 * Samples berechnet, die Stream-PTS dient nur noch zur (Re-)Synchronisation.
 * Portiert aus skyjet18/exteplayer3 v185 (Commit 7e72179). */
typedef struct
{
    int64_t  anchorPts;  // 90 kHz, INVALID_PTS_VALUE = nicht synchronisiert
    int64_t  samples;    // seit anchorPts eingespeiste Samples
    int32_t  sampleRate;
    int32_t  trackId;
    uint32_t avIdx;
} AacPtsDejitter_t;

static void aac_pts_dejitter_reset(AacPtsDejitter_t *s)
{
    s->anchorPts  = INVALID_PTS_VALUE;
    s->samples    = 0;
    s->sampleRate = 0;
    s->trackId    = -1;
    s->avIdx      = 0;
}

static int32_t aac_get_frame_samples(const AVPacket *packet, AVStream *stream, int32_t *sampleRate)
{
    static const int32_t adtsSampleRates[] = {96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350};
    const uint8_t *d = packet->data;

    if (d && packet->size >= 7 && 0xFF == d[0] && 0xF0 == (d[1] & 0xF6))
    {
        uint32_t sfi = (d[2] >> 2) & 0x0F;
        if (sfi < sizeof(adtsSampleRates) / sizeof(adtsSampleRates[0]))
        {
            *sampleRate = adtsSampleRates[sfi];
            return ((d[6] & 0x03) + 1) * 1024;
        }
        return 0;
    }

    *sampleRate = get_codecpar(stream)->sample_rate;
    if (*sampleRate <= 0)
    {
        return 0;
    }

    /* Bei AAC ist die Framelaenge codec-seitig fest (ueblicherweise 1024
     * Samples). frame_size hat Vorrang vor packet->duration, weil Container
     * wie Matroska eine 1ms-Zeitbasis nutzen und 21,333ms auf 21ms (1008
     * Samples statt 1024) abrunden - das liess den Dejitter-Samplezaehler
     * bei jedem Frame um 16 Samples driften. */
    if (get_codecpar(stream)->frame_size > 0)
    {
        return get_codecpar(stream)->frame_size;
    }

    if (packet->duration > 0)
    {
        int32_t samples = (int32_t)av_rescale_q(packet->duration, stream->time_base, (AVRational){1, *sampleRate});
        int32_t profile = get_codecpar(stream)->profile;

        /* Fehlt frame_size (z.B. bei HE-AAC/SBR ohne gesetztes Profil-Feld), driftet
         * dieselbe grobe Container-Zeitbasis weiterhin: 2016 statt 2048 Samples.
         * Auf das naechste Vielfache von 1024 runden, ausser bei LD/ELD, die eine
         * andere Framegroesse haben. */
        if (profile != AV_PROFILE_AAC_LD && profile != AV_PROFILE_AAC_ELD && samples >= 512)
        {
            int32_t snapped = ((samples + 512) / 1024) * 1024;
            if (FFABS(snapped - samples) * 20 <= snapped)
            {
                return snapped;
            }
        }
        return samples;
    }

    return 1024;
}

static int64_t aac_pts_dejitter(AacPtsDejitter_t *s, const AVPacket *packet, AVStream *stream, int32_t trackId, uint32_t avIdx, int64_t pts)
{
    int32_t sampleRate = 0;
    int32_t frameSamples = 0;

    if (pts == INVALID_PTS_VALUE || 0 == aac_pts_dejitter_ms ||
        (frameSamples = aac_get_frame_samples(packet, stream, &sampleRate)) <= 0)
    {
        aac_pts_dejitter_reset(s);
        return pts;
    }

    if (s->anchorPts != INVALID_PTS_VALUE && s->sampleRate == sampleRate &&
        s->trackId == trackId && s->avIdx == avIdx)
    {
        int64_t expected = (s->anchorPts + av_rescale(s->samples, 90000, sampleRate)) & 0x1FFFFFFFFLL;
        /* Differenz mit Behandlung des 33-Bit-PTS-Ueberlaufs */
        int64_t diff = ((pts - expected + 0x100000000LL) & 0x1FFFFFFFFLL) - 0x100000000LL;
        int64_t absDiff = diff < 0 ? -diff : diff;

        if (absDiff <= (int64_t)aac_pts_dejitter_ms * 90)
        {
            ffmpeg_printf(200, "AAC PTS %"PRId64" -> %"PRId64" (diff %"PRId64")\n", pts, expected, diff);
            s->samples += frameSamples;
            return expected;
        }

        ffmpeg_printf(10, "AAC PTS resync, diff %"PRId64" ms\n", diff / 90);
        RAW_DEBUG_LOG("[exteplayer3] AAC PTS resync, diff %"PRId64" ms\n", diff / 90);
    }

    s->anchorPts  = pts;
    s->samples    = frameSamples;
    s->sampleRate = sampleRate;
    s->trackId    = trackId;
    s->avIdx      = avIdx;
    return pts;
}

static int64_t applyPtsOffset(int64_t rawPts, int64_t offset)
{
    if (rawPts == INVALID_PTS_VALUE)
    {
        return INVALID_PTS_VALUE;
    }

    int64_t corrected = rawPts - offset;

    /* negativ oder > 33-Bit-PES-Grenze ist unplausibel - lieber verwerfen
     * als ein Fantasie-PTS an die Hardware schreiben. */
    if (corrected < 0 || corrected > 0x1FFFFFFFFLL)
    {
        return INVALID_PTS_VALUE;
    }

    return corrected;
}

#define PTS_OFFSET_CACHE_SIZE 4

/* Schwellwert fuer die Sprungerkennung bei gleichbleibendem Stream-Pointer
 * (90kHz-PTS-Takt). Urspruenglich 30s; experimentell auf 3s gesenkt
 * (2026-07-26), da ein beobachtetes Wiederholungs-Muster bei einem
 * Werbe-Uebergang eine interne ~30s-Oszillation zeigte, die exakt an der
 * alten Schwelle vorbeirutschte (30,0s, nicht > 30s). 3s liegt weiterhin
 * weit ueber normalem Frame-zu-Frame-Jitter/B-Frame-Reordering (typischerweise
 * << 1s), aber komfortabel unter jeder bisher beobachteten echten
 * Splice-Groessenordnung. Durch die Cross-Track-Kopplung und die
 * Plausibilitaetspruefung ist ein zu frueh ausgeloester Relearn ungefaehrlich
 * (er verankert sich wieder an der bestehenden Kontinuitaet) -- daher
 * vertretbar, auch ohne abschliessend geklaerten Beweis fuer den exakten
 * Nutzen in diesem einen Fall. */
#define PTS_JUMP_RELEARN_THRESHOLD (3LL * 90000LL)

/* Kaskaden-Schutz gegen eine Flut von Relearns auf derselben Spur in
 * kurzer Zeit (kaputte Rohzeitstempel in einem Werbespot statt eines
 * einzelnen echten Ad-Splice-Sprungs). Mehr als RELEARN_STORM_THRESHOLD
 * Relearns, bei denen jeweils keine RELEARN_STORM_WINDOW_US seit dem
 * vorherigen Relearn derselben Spur vergangen sind, gelten als Kaskade. */
#define RELEARN_STORM_WINDOW_US (2LL * 1000000LL)
#define RELEARN_STORM_THRESHOLD 4

/* Cross-Track-Kopplung gegen dauerhaften AV-Versatz (beobachtet
 * 2026-07-26: Video wechselt auf einen neuen Pointer und lernt einen Offset
 * rein aus seiner eigenen Historie, waehrend Audio unveraendert beim alten
 * Pointer bleibt -- Ergebnis war ein dauerhafter Versatz von 5,83s). Siehe
 * resolveAndCachePtsOffset() fuer die Verwendung. Zwei Absicherungen:
 * (1) knownGoodAVDelta nur bei plausibler Differenz nachziehen, damit ein
 * einseitiger Haenger (eine Spur steht, die andere laeuft normal) das Delta
 * nicht auf einen Fantasiewert hochtreibt; (2) Cross-Anchoring nur, wenn die
 * andere Spur "frisch" ist (kuerzlich noch ein gueltiges Update hatte),
 * sonst wuerde z.B. ein komplett stummer Werbespot die andere Spur an einen
 * minutenalten Wert zurückreissen. */
static int64_t knownGoodAVDelta = 0; /* erwartete audioPts - videoPts Differenz */
/* Die alte Grenze von 2,0s war fuer den kurzen Einzel-Ausreisser direkt nach
 * einem Sprung gedacht, schuetzt aber nicht gegen eine ueber viele Minuten
 * anhaltende Serie von Relearns (mehrere Werbespots, 15-30s auseinander). Die
 * Grace-Period (siehe g_avDeltaRelearnGrace) ist zwischen den Relearns
 * laengst abgelaufen, in dieser Zeit lief feedAVDeltaSample() ungebremst und
 * hat eine echte, aber falsche ~1,2s-Differenz haeppchenweise als "plausibel"
 * akzeptiert, bis die EMA dort ankam (beobachtet: knownGoodAVDelta bis
 * 104.878 Ticks). Der normale/gesunde Bereich liegt bei nur +-100-115ms --
 * 500ms liegt mit klarem Sicherheitsabstand darueber, aber weit unter den
 * schaedlichen ~1,2s. */
#define AV_DELTA_PLAUSIBLE_LIMIT (45000LL) /* 500ms */
#define OTHER_TRACK_FRESHNESS_LIMIT 200
/* Ergaenzung zum reinen Paketzaehler oben: 700ms liegt deutlich ueber
 * normalem Demuxer-Interleaving-Jitter zwischen Audio/Video, reagiert aber
 * schnell genug, um eine binnen Sekunden verstummende Spur (stummer
 * Werbespot) nicht mehr als "frisch" durchgehen zu lassen. */
#define OTHER_TRACK_FRESHNESS_US (700LL * 1000LL)

/* Folgenuebergang bei Server-Side Ad Insertion (SSAI, ca. 1,12s Bild/Ton-
 * Versatz nach mehrstuendigem Dauerlauf beobachtet): otherTrackFresh prueft
 * nur, ob die GEGENSPUR kuerzlich Pakete lieferte, nicht aber, ob die
 * EIGENE Spur selbst gerade durchgehend lief. Bei einem Discontinuity-
 * Sprung (getrennte Audio/Video-Renditions, Segment-Downloads laufen leicht
 * versetzt ab, z.B. 1s Differenz) hatte Video seine alte Historie keine
 * Sekunde unterbrochen, durfte wegen otherTrackFresh aber trotzdem auf
 * Audios bereits in die neue Folge vorgelaufene Position cross-ankern --
 * der alte, bis dahin exakt synchrone AV-Versatz ging verloren. Schwelle
 * deutlich ueber dem normalen Segment-Download-Versatz (hier ~1s), aber
 * weit unter einem echten Rebuffering/Standbild (siehe
 * AV_DELTA_FREEZE_GAP_SECONDS, 15s). */
#define TRACK_STALL_THRESHOLD_US (2LL * 1000000LL)

/* Server-seitiger Encoder-Bug (bei einem gemeldeten IPTV-Sender
 * beobachtet): manche IPTV-Feeds liefern Audio und Video auf komplett unterschiedlichen
 * PTS-Epochen (hier per ffprobe am Rohsegment bestaetigt: Audio startet bei
 * ca. 48,0h, Video bei ca. 21,6h -- 26,48h Versatz, waehrend die direkt
 * benachbarte Variante desselben Anbieters nur ~9,6ms Versatz hat). Der
 * sessionBasePts-Mechanismus unten uebernimmt einen solchen Versatz
 * unveraendert 1:1 in die korrigierte PTS -- die Broadcom-Hardware wartet
 * dann auf eine STC-Zeit, die nie (oder erst viele Stunden spaeter)
 * erreicht wird, Ton bleibt stumm, obwohl die Audiodaten im Stream
 * vorhanden sind. Eine Differenz in dieser Groessenordnung ist fuer
 * echten, im Container gewollten A/V-Versatz (siehe
 * AV_DELTA_PLAUSIBLE_LIMIT, 500ms) niemals plausibel. */
#define PTS_EPOCH_MISMATCH_THRESHOLD (5LL * 90000LL) /* 5s */

/* Diagnose (2026-07-26): misst den TATSAECHLICHEN Verlauf von knownGoodAVDelta
 * direkt, statt ihn nur indirekt aus Offset-Werten verschiedener Relearn-
 * Ereignisse zu erschliessen -- Grundlage, um zwischen "driftet durch
 * kontinuierliches Update" und "pendelt sich auf einen stabilen Puffer-Bias
 * ein" zu unterscheiden. Wertbasiert statt zeitbasiert gedrosselt (nur bei
 * Aenderung >= 100ms), keine time_t-Arithmetik in der Drossel-Bedingung --
 * bewusst anders als der fehlerhafte Zeit-basierte Ansatz vom selben Tag. */
static int64_t lastLoggedAVDelta = -999999;
#define AV_DELTA_LOG_STEP (9000LL) /* 100ms */

#define AV_DELTA_EMA_DIVISOR 32 /* Glaettungsfaktor des gleitenden Mittelwerts */

static void updateKnownGoodAVDelta(int64_t currentDelta, bool otherTrackFreshForDelta)
{
    /* Die Plausibilitaetsgrenze (< 2s) allein reicht nicht, wenn eine Spur
     * laenger haengt (z.B. Video mehrere Minuten eingefroren) - die andere
     * Spur laeuft normal weiter, currentDelta waechst dabei SCHRITTWEISE durch
     * den plausiblen
     * Bereich (jeder einzelne Schritt < 2s), bis es beim naechsten echten
     * Sprung mit einem bereits korrumpierten Delta (~1,66s beobachtet)
     * verankert wird. Die bestehende Frische-Pruefung schuetzte bisher nur
     * die Anker-Wahl (own/cross), nicht die Delta-Aktualisierung selbst --
     * daher hier zusaetzlich: keine Aktualisierung, wenn die andere Spur
     * gerade nicht frisch ist. */
    if (!otherTrackFreshForDelta)
    {
        return;
    }
    if (llabs(currentDelta) >= AV_DELTA_PLAUSIBLE_LIMIT)
    {
        return;
    }
    /* Gleitender Mittelwert statt direkter Uebernahme: currentDelta oszilliert
     * durch Demuxer-Interleaving kontinuierlich um +-100-115ms (direkt
     * gemessen, 2026-07-26) -- bleibt dabei
     * ueber mehrere Relearn-Ereignisse hinweg stabil in derselben Bandbreite,
     * driftet nicht weiter aus. Eine direkte Uebernahme wuerde bei jedem
     * Cross-Anchor-Ereignis zufaellig eine der beiden Oszillations-Phasen
     * einfrieren. Der Mittelwert bleibt anders als ein einmaliges Einfrieren
     * weiterhin anpassungsfaehig, falls sich die tatsaechliche Beziehung
     * spaeter legitim aendert (z.B. anders codierte Werbe-Inhalte). */
    knownGoodAVDelta += (currentDelta - knownGoodAVDelta) / AV_DELTA_EMA_DIVISOR;

    /* Harte Absicherung zusaetzlich zur Plausibilitaetsgrenze oben: currentDelta
     * ist durch den fruehen Return bereits auf +-AV_DELTA_PLAUSIBLE_LIMIT
     * begrenzt, die EMA sollte also rein rechnerisch nie darueber hinauswandern
     * -- dieser Clamp ist die explizite Garantie dafuer, falls knownGoodAVDelta
     * aus einer frueheren Session/einem frueheren Zustand ausserhalb dieses
     * Bereichs startet. */
    if (knownGoodAVDelta > AV_DELTA_PLAUSIBLE_LIMIT)
    {
        knownGoodAVDelta = AV_DELTA_PLAUSIBLE_LIMIT;
    }
    else if (knownGoodAVDelta < -AV_DELTA_PLAUSIBLE_LIMIT)
    {
        knownGoodAVDelta = -AV_DELTA_PLAUSIBLE_LIMIT;
    }

    if (g_verbose_logging && llabs(knownGoodAVDelta - lastLoggedAVDelta) >= AV_DELTA_LOG_STEP)
    {
        lastLoggedAVDelta = knownGoodAVDelta;
        FILE *dlog = fopen("/tmp/exteplayer3_av_delta.log", "a");
        if (dlog)
        {
            fprintf(dlog, "%ld AV_DELTA_CHANGE knownGoodAVDelta=%lld\n",
                    (long)time(NULL), (long long)knownGoodAVDelta);
            fclose(dlog);
        }
    }
}

/* Der own/cross-Trust-Mechanismus oben schuetzt nur die Anker-KETTE (Serien
 * von anchor=own waehrend die Gegenspur haengt). Er schuetzt NICHT die
 * Qualitaet eines einzelnen, formal frischen UND vertrauenswuerdigen
 * Cross-Deltas selbst. Beobachtet: nach einem laengeren (100s+) Totalausfall
 * beider Spuren gleichzeitig (keine neue Pakete, siehe Kommentar an
 * totalPacketCounter) sprang knownGoodAVDelta
 * trotz durchgehend anchor=cross binnen weniger Sekunden von ~0,3s auf
 * ~1,3s. Grund: OTHER_TRACK_FRESHNESS_LIMIT ist rein paketzaehlerbasiert --
 * waechst totalPacketCounter waehrend des gesamten Freezes kaum (weil BEIDE
 * Spuren gleichzeitig keine neuen Pakete bekommen), sieht der Paketabstand
 * beim gemeinsamen Wiederanlauf trotzdem "frisch" aus, obwohl in echter
 * Wanduhrzeit eine riesige Luecke bestand. Zusaetzlich starten Video und
 * Audio nach so einem Totalausfall nicht zwingend phasengleich wieder
 * (Ad-Stitcher-Neustart, unterschiedliche Puffertiefen) -- der allererste
 * Cross-Wert danach ist daher strukturell unzuverlaessiger als im
 * Normalbetrieb, in dem die Gegenspur durchgehend mitlief. */
#define AV_DELTA_FREEZE_GAP_SECONDS 15
#define AV_DELTA_CONFIRM_COUNT 4
#define AV_DELTA_CONFIRM_MAX_SPREAD (9000LL * 2) /* 200ms erlaubte Streuung zwischen den Bestaetigungswerten */

static int pendingConfirmCount = 0;
static int64_t pendingConfirmValues[AV_DELTA_CONFIRM_COUNT];

/* Mehrere kurze Werbeclips hintereinander loesen jeweils einen eigenen
 * (kurzen) PTS-Sprung/Relearn aus -- keiner davon einzeln lang genug fuer
 * AV_DELTA_FREEZE_GAP_SECONDS, die bestehende Bestaetigungsphase unten greift
 * also nicht. Direkt nach einem Relearn koennen Audio- und Videopakete des
 * neuen Clips durch Demuxer-/Segment-Puffer-Asymmetrie kurzzeitig deutlich
 * schiefer zueinander stehen als im eingeschwungenen Zustand (beobachtet:
 * currentDelta ~1,4s ueber mehrere Pakete). Ohne Gegenmassnahme zieht die EMA
 * knownGoodAVDelta darauf hoch, mit permanentem A/V-Versatz als Folge. Fix:
 * nach jedem Relearn fuer eine kurze Paketanzahl gar nicht neu lernen, bis
 * sich beide Spuren auf der neuen Zeitachse eingependelt haben. */
#define AV_DELTA_RELEARN_GRACE_PACKETS 60
static int g_avDeltaRelearnGrace = 0;

/* crossTarget rechnet mit dem jeweils AKTUELLEN knownGoodAVDelta. Jeder
 * Relearn verankert seinen neuen Offset exakt auf diesem (womoeglich schon
 * leicht verschobenen) Zielwert, wodurch das naechste gemessene currentDelta
 * zwangslaeufig nahe am vorherigen Stand liegt und die EMA nur noch in eine
 * Richtung weiterwandern kann -- beobachtet: mehrere aufeinanderfolgende
 * Werbeblocke trieben den Wert schrittweise und dauerhaft hoch, nie wieder
 * runter. Fix: sobald eine laengere Serie von Samples ohne Relearn eng
 * beieinander liegt (100 Pakete, Streuung < 200ms, gleiches Prinzip wie die
 * bestehende Freeze-Bestaetigungsphase oben), wird baselineAVDelta EINMALIG
 * fest eingefroren. Ab dann zielt crossTarget auf diesen unveraenderlichen
 * Wert statt auf den weiterhin wandernden knownGoodAVDelta, die
 * Rueckkopplung ist damit durchbrochen. Bewusst KEIN Sonderfall fuer "erster
 * Relearn der Session" -- ein normaler Spielfilm laeuft oft 20-45 Minuten
 * ganz ohne Relearn durch, eine solche Einschraenkung wuerde den Lock
 * waehrend der stoerungsfreien Filmphase blockieren und ausgerechnet im
 * ersten Werbespot danach scharf werden lassen. Zappt man dagegen mitten in
 * einen laufenden Werbespot, ist auch dessen eigener, fuer sich genommen
 * gesunder A/V-Versatz (einzelne Spots sind intern selbst synchron, die
 * Asynchronitaet entsteht erst an den Schnittkanten) ein brauchbarer
 * Ankerpunkt -- es gibt keinen "falschen" Clip zum Einfrieren. */
#define BASELINE_LOCK_STABLE_PACKETS 100
#define BASELINE_LOCK_MAX_SPREAD (9000LL * 2) /* 200ms */
/* Ein Stillstand von ueber einer Minute (ueber 100s unverschluesselte
 * Werbesegmente beobachtet) laesst den AV-Versatz beim Wiederanlauf fuer
 * eine ganze Weile konstant bei einem stark verzerrten, aber UNTEREINANDER
 * konsistenten Wert liegen (beobachtet: ~488ms) -- BASELINE_LOCK_MAX_SPREAD
 * allein schuetzt davor nicht, die prueft nur die Streuung zwischen den
 * Samples, nie deren Absolutbetrag. Echter Sende-Lippensynchron-Versatz
 * liegt praktisch immer deutlich unter 150ms. Dieses Limit gilt
 * UNABHAENGIG von resumedFromLongFreeze: auch ein einzelner, aus anderem
 * Grund unplausibler Ausreisser soll die laufende Akkumulation nie
 * vergiften. */
#define BASELINE_LOCK_MAX_PLAUSIBLE_DELTA (9000LL * 15 / 10) /* 150ms */
static int64_t baselineAVDelta = 0;
static int baselineAVDeltaLocked = 0;
static int baselineStableCount = 0;
static int64_t baselineStableMin = 0;
static int64_t baselineStableMax = 0;
static int64_t baselineStableSum = 0;
/* Zusaetzliche Beruhigungsphase nach einem langen Freeze (siehe oben):
 * baselineStableCount wird bei resumedFromLongFreeze zwar sofort auf 0
 * zurueckgesetzt, aber ein danach konstant falscher Wert koennte sich
 * innerhalb weniger Sekunden erneut auf BASELINE_LOCK_STABLE_PACKETS
 * aufbauen, bevor sich AV-Sync/Decoderpuffer wirklich beruhigt haben. Fuer
 * die folgenden 500 Pakete (bei 25-30fps ca. 17-20s) akkumuliert die
 * Baseline-Lock-Schleife deshalb gar nicht erst. */
static int g_baselineLockFreezeCooldown = 0;

/* Wrapper um updateKnownGoodAVDelta(): nach einem erkannten langen Freeze
 * (resumedFromLongFreeze) werden die ersten AV_DELTA_CONFIRM_COUNT Cross-
 * Delta-Werte nur gesammelt statt sofort in die EMA zu uebernehmen. Erst wenn
 * sie untereinander konsistent sind (Streuung < AV_DELTA_CONFIRM_MAX_SPREAD),
 * wird ihr Mittelwert einmalig an updateKnownGoodAVDelta() weitergereicht.
 * Sind sie zu inkonsistent, wird die Bestaetigungsphase verworfen (kein
 * Update) statt einen unsicheren Wert zu uebernehmen -- der naechste erkannte
 * Freeze-Wiederanlauf (oder ein neuer PTS-Sprung im Normalbetrieb) bekommt
 * dann eine neue Chance. Ausserhalb einer Bestaetigungsphase (Normalbetrieb)
 * verhaelt sich der Wrapper transparent wie ein direkter Aufruf. */
static void feedAVDeltaSample(int64_t currentDelta, bool otherTrackFresh, bool otherTrackFreshForDelta, bool resumedFromLongFreeze)
{
    if (g_avDeltaRelearnGrace > 0)
    {
        /* Beruhigungsphase nach einem Relearn (siehe AV_DELTA_RELEARN_GRACE_PACKETS
         * oben): dieses Sample stammt moeglicherweise noch aus der kurzen
         * Umstellungsphase zwischen altem und neuem Clip -- weder lernen noch
         * als Bestaetigungswert fuer eine laufende Freeze-Confirm-Phase
         * verwenden, und auch nicht fuer das Baseline-Lock-Tracking unten. */
        g_avDeltaRelearnGrace--;
        return;
    }
    if (llabs(currentDelta) >= AV_DELTA_PLAUSIBLE_LIMIT)
    {
        return;
    }

    /* Das Baseline-Lock-Tracking (siehe BASELINE_LOCK_STABLE_PACKETS oben)
     * bewusst nur an otherTrackFresh (Paket-Aktualitaet) koppeln, NICHT an
     * otherTrackTrusted (= otherTrackFreshForDelta unten). trusted schuetzt
     * die EMA vor einem unsicheren "own"-Anker NACH einem Relearn --
     * waehrend einer langen, ununterbrochenen Normalwiedergabe (kein
     * einziger Relearn seit dem bewusst own-verankerten Sessionstart) bleibt
     * trusted aber die GESAMTE Zeit false, obwohl die Messung hier maximal
     * zuverlaessig ist (beide Spuren laufen unangetastet auf ihrer eigenen,
     * realen Zeitachse). Mit der strengen trusted-Bedingung kaeme der Lock
     * ausgerechnet in der sichersten Phase (langer stabiler Hauptfilm vor
     * der ersten Werbung) nie zum Zug -- beobachtet: mehrere Minuten
     * stabiler Vorlauf, Lock trotzdem nie ausgeloest, weil
     * otherTrackFreshForDelta die ganze Zeit false war. */
    /* Die Baseline-Lock-Akkumulation oben kannte resumedFromLongFreeze
     * zunaechst nicht, anders als die EMA-Bestaetigungsphase weiter unten.
     * Nach einem langen Stillstand (siehe hls.c-Discontinuity-Starvation-
     * Fix) sprang sie sofort auf die noch verzerrten Aufholwerte an und
     * verankerte sich innerhalb derselben Sekunde auf einem dauerhaft
     * falschen Lippensynchron-Versatz, weil baselineAVDeltaLocked danach
     * nie wieder zuruecksetzt. Schwellen selbst (BASELINE_LOCK_STABLE_PACKETS/
     * _MAX_SPREAD) bewusst unangetastet gelassen, da sie bereits gegen einen
     * aehnlichen Ratschen-Effekt hochgesetzt wurden, sie lockern wuerde genau
     * dort wieder oeffnen. Stattdessen: nach einem erkannten langen Freeze die
     * Akkumulation selbst verwerfen, damit sie erst wieder auf frischen,
     * nicht mehr vom Freeze verzerrten Werten neu aufbaut. */
    if (resumedFromLongFreeze)
    {
        baselineStableCount = 0;
        g_baselineLockFreezeCooldown = 500;
    }
    if (g_baselineLockFreezeCooldown > 0)
    {
        g_baselineLockFreezeCooldown--;
        baselineStableCount = 0;
    }
    /* Unplausible Einzelwerte sollen die laufende Akkumulation nie vergiften
     * oder gar als Kandidat durchrutschen, unabhaengig von resumedFromLong-
     * Freeze/Cooldown oben (siehe BASELINE_LOCK_MAX_PLAUSIBLE_DELTA). */
    if (llabs(currentDelta) > BASELINE_LOCK_MAX_PLAUSIBLE_DELTA)
    {
        baselineStableCount = 0;
    }

    if (!baselineAVDeltaLocked && otherTrackFresh && g_baselineLockFreezeCooldown == 0 &&
        llabs(currentDelta) <= BASELINE_LOCK_MAX_PLAUSIBLE_DELTA)
    {
        if (baselineStableCount == 0)
        {
            baselineStableMin = baselineStableMax = currentDelta;
            baselineStableSum = currentDelta;
            baselineStableCount = 1;
        }
        else
        {
            int64_t newMin = currentDelta < baselineStableMin ? currentDelta : baselineStableMin;
            int64_t newMax = currentDelta > baselineStableMax ? currentDelta : baselineStableMax;
            if ((newMax - newMin) >= BASELINE_LOCK_MAX_SPREAD)
            {
                baselineStableMin = baselineStableMax = currentDelta;
                baselineStableSum = currentDelta;
                baselineStableCount = 1;
            }
            else
            {
                baselineStableMin = newMin;
                baselineStableMax = newMax;
                baselineStableSum += currentDelta;
                baselineStableCount++;
            }
        }
        if (baselineStableCount >= BASELINE_LOCK_STABLE_PACKETS)
        {
            int64_t candidate = baselineStableSum / baselineStableCount;
            if (llabs(candidate) <= BASELINE_LOCK_MAX_PLAUSIBLE_DELTA)
            {
                baselineAVDelta = candidate;
                baselineAVDeltaLocked = 1;
                if (g_verbose_logging)
                {
                    FILE *dlog = fopen("/tmp/exteplayer3_av_delta.log", "a");
                    if (dlog)
                    {
                        fprintf(dlog, "%ld AV_DELTA_BASELINE_LOCKED value=%lld\n",
                                (long)time(NULL), (long long)baselineAVDelta);
                        fclose(dlog);
                    }
                }
            }
            else
            {
                /* Kann durch die Einzelwert-Pruefung oben eigentlich nicht
                 * mehr vorkommen (jeder einzelne Sample lag ja schon
                 * innerhalb des Limits, der Mittelwert dann erst recht) --
                 * als zusaetzliche Absicherung trotzdem verwerfen statt
                 * blind zu verankern. */
                baselineStableCount = 0;
            }
        }
    }

    if (baselineAVDeltaLocked || !otherTrackFreshForDelta)
    {
        /* Entweder bereits gesperrt (EMA wird nicht mehr gebraucht) oder die
         * Gegenspur ist fuer die EMA-Zufuehrung nicht vertrauenswuerdig genug
         * -- das Baseline-Lock-Tracking oben lief davon unabhaengig bereits. */
        return;
    }

    if (resumedFromLongFreeze)
    {
        pendingConfirmCount = 0; /* neuer Freeze -- alte Bestaetigungswerte verwerfen */
    }

    if (resumedFromLongFreeze || pendingConfirmCount > 0)
    {
        if (pendingConfirmCount < AV_DELTA_CONFIRM_COUNT)
        {
            pendingConfirmValues[pendingConfirmCount] = currentDelta;
            pendingConfirmCount++;
        }
        if (pendingConfirmCount < AV_DELTA_CONFIRM_COUNT)
        {
            return; /* noch nicht genug Bestaetigungswerte gesammelt */
        }

        int64_t minVal = pendingConfirmValues[0];
        int64_t maxVal = pendingConfirmValues[0];
        int64_t sum = pendingConfirmValues[0];
        int i;
        for (i = 1; i < AV_DELTA_CONFIRM_COUNT; i++)
        {
            if (pendingConfirmValues[i] < minVal) minVal = pendingConfirmValues[i];
            if (pendingConfirmValues[i] > maxVal) maxVal = pendingConfirmValues[i];
            sum += pendingConfirmValues[i];
        }
        pendingConfirmCount = 0; /* Bestaetigungsphase abgeschlossen (erfolgreich oder nicht) */

        if ((maxVal - minVal) >= AV_DELTA_CONFIRM_MAX_SPREAD)
        {
            if (g_verbose_logging)
            {
                FILE *dlog = fopen("/tmp/exteplayer3_av_delta.log", "a");
                if (dlog)
                {
                    fprintf(dlog, "%ld AV_DELTA_CONFIRM_REJECTED spread=%lld\n",
                            (long)time(NULL), (long long)(maxVal - minVal));
                    fclose(dlog);
                }
            }
            return;
        }
        currentDelta = sum / AV_DELTA_CONFIRM_COUNT;
    }

    updateKnownGoodAVDelta(currentDelta, true);
}

typedef struct
{
    void   *streamPtr;
    int64_t offset;
    int     learned;
    /* true = Offset wurde zuletzt gegen eine frische Gegenspur gelernt
     * (anchor=cross), false = nur gegen die eigene Historie (anchor=own).
     * Verhindert, dass ein Offset, der waehrend eines Freezes der Gegenspur
     * mehrfach nur gegen sich selbst neu gelernt wurde, per Cross-Anchor an
     * die Gegenspur weitergereicht wird oder in knownGoodAVDelta einsickert
     * (siehe resolveAndCachePtsOffset/updateKnownGoodAVDelta-Aufrufe unten;
     * Fund 2026-07-27: Video fror ~4,8s bei einem Mehrfach-Ad-Splice ein,
     * Audio lernte in dieser Zeit mehrfach hintereinander anchor=own und
     * driftete dabei auf einen um ~1,4s verschobenen Offset, der danach von
     * Video per Cross-Anchor uebernommen und von knownGoodAVDelta als neuer
     * "gueltiger" Wert geglaettet wurde). */
    bool    trusted;
    /* Manche kaputten Werbespots liefern fortlaufend wild springende
     * Rohzeitstempel (beobachtet: >20 Relearns in ca. 1,2s, Offset-Betrag
     * waechst dabei stark an). Die Jump-Erkennung ist bewusst so gebaut,
     * dass JEDER einzelne Sprung > PTS_JUMP_RELEARN_THRESHOLD sofort neu
     * verankert wird (fuer den Normalfall "ein Ad-Splice = ein Sprung"
     * richtig), hat aber keine Bremse fuer eine Flut solcher Spruenge auf
     * derselben Spur. Per Cross-Anchor (anchor=cross) wird ein auf diese
     * Weise verunglueckter Relearn-Wert zudem sofort an die jeweils andere
     * Spur weitergereicht, die dann ihrerseits neu verankert -- ein
     * Ping-Pong, das sich gegenseitig hochschaukelt. lastRelearnMonoUs und
     * recentRelearnCount erkennen diese Flut (siehe resolveAndCachePtsOffset)
     * und schalten die betroffene Spur voruebergehend auf reinen Own-Anker
     * (keine weitere Drift, Position bleibt gepinnt) und trusted=false
     * (verhindert, dass die Gegenspur den verunglueckten Wert uebernimmt). */
    int64_t lastRelearnMonoUs;
    int     recentRelearnCount;
} PtsOffsetCacheEntry_t;

/* Lernt (einmalig) oder nutzt einen bereits bekannten Offset fuer einen
 * konkreten AVStream-Pointer. Anders als eine einzelne veraenderliche
 * Offset-Variable wird der Offset pro Pointer dauerhaft eingefroren:
 * springt der Demuxer waehrend eines Ad-Splices ueber mehrere Sekunden
 * zwischen zwei AVStream-Objekten hin und her (beobachtet 2026-07-25/26),
 * wird fuer beide Pointer nur je einmal gelernt statt bei jedem Wechsel neu
 * (und damit potentiell falsch) berechnet zu werden.
 *
 * Zusaetzlich: manche Ad-Splices behalten denselben AVStream-Pointer bei,
 * aber der rohe Zeitstempel macht trotzdem einen riesigen Sprung (beobachtet
 * 2026-07-26: Sprung von PTS~33 Mio. auf ~8,58 Mrd., positiv und < 2^33,
 * besteht daher applyPtsOffset()'s Plausibilitaetspruefung unbemerkt). Da
 * hier kein Pointer-Wechsel als Signal existiert, wird zusaetzlich die
 * absolute Differenz zum letzten guten Wert ueberwacht: bei Ueberschreiten
 * von PTS_JUMP_RELEARN_THRESHOLD wird der Offset fuer denselben Pointer
 * sofort neu gelernt statt an einem erkennbar veralteten Wert festzuhalten.
 *
 * otherTrack*-Parameter beziehen sich auf die jeweils ANDERE Spur (Video
 * beim Audio-Aufruf, Audio beim Video-Aufruf) und dienen ausschliesslich dem
 * Cross-Track-Anchoring oben; isAudio steuert das Vorzeichen von
 * knownGoodAVDelta. packetCounterAtLastGoodPts wird bei jedem gueltigen
 * Update der EIGENEN Spur auf totalPacketCounter gesetzt. */
/* Live-DASH-Tonspurwechsel ohne Seek: Alle Audio-Repraesentationen liegen auf derselben
 * DASH-Zeitachse wie das Video. Die neue Spur startet aber am Beginn ihres (rund 2s
 * langen) Segments, also VOR der aktuellen Position. Ein Cross-Anchor auf das letzte
 * Video-PTS wuerde dieses aeltere erste Paket auf "jetzt" legen und die ganze Spur um
 * ein Segment nach hinten verschieben. Deshalb erbt die neue Spur den Offset der
 * zuletzt aktiven Audiospur. */
static volatile int g_audioSwitchInheritOffset = 0;
static int64_t g_lastAudioOffsetUsed = 0;
static int g_haveLastAudioOffset = 0;

/* Diagnose-Zaehler fuer den SSAI-Werbe-Standbild-Verdacht (Ton laeuft
 * weiter, Bild friert auf dem letzten Frame vor der Werbung ein): soll
 * trennen, ob Videopakete bei einem Werbeuebergang ueberhaupt noch vom
 * Demuxer kommen (g_videoPacketsSeenFromDemuxer, direkt am AVPacket-Typ
 * gemessen, VOR jedem Id-Abgleich/Routing), ob sie an der Live-
 * Duplikatbremse haengen bleiben (isTSLiveMode, siehe lastVideoDts,
 * g_videoPacketsDiscardedDup), oder ob sie zwar durchkommen aber am
 * Hardware-Write scheitern (g_videoPacketsWritten/g_videoBytesWritten).
 * Nur bei g_verbose_logging aktiv, einmal pro Sekunde eine Summenzeile nach
 * /tmp/exteplayer3_video_pipeline.log statt pro Paket, damit auch ein
 * stundenlanger Stillstand keine Logflut erzeugt. Zusaetzlich eine
 * Detailzeile mit dts/lastVideoDts/pts nach
 * /tmp/exteplayer3_video_discard.log, aber hoechstens alle 2s eine, aus
 * demselben Grund. */
static int64_t g_videoPacketsSeenFromDemuxer = 0;
static int64_t g_videoPacketsDiscardedDup = 0;
static int64_t g_videoPacketsWritten = 0;
static int64_t g_videoBytesWritten = 0;
static int64_t g_lastVideoPipelineLogMonoUs = 0;
static int64_t g_lastVideoDiscardLogMonoUs = 0;

static int64_t resolveAndCachePtsOffset(PtsOffsetCacheEntry_t *cache, int cacheSize,
                                         void *streamPtr, int64_t rawPts,
                                         int64_t *lastGoodPts, int *nextSlot, const char *trackTag,
                                         int isAudio, int64_t otherTrackLastGoodPts,
                                         int64_t otherTrackPacketCounterAtLastGood,
                                         int64_t otherTrackMonoUsAtLastGood,
                                         bool otherTrackTrusted,
                                         int64_t totalPacketCounter,
                                         int64_t *packetCounterAtLastGoodPts,
                                         time_t *wallClockAtLastGoodPts,
                                         int64_t *monoUsAtLastGoodPts,
                                         bool *outTrusted,
                                         int64_t *sessionBasePts,
                                         bool suppressDeltaLearning,
                                         bool *justSeeked)
{
    int64_t nowUs = av_gettime_relative();
    /* Der reine Paketzaehler-Vergleich oben braucht bei z.B. 25fps bis zu 8s,
     * bis eine komplett verstummte Gegenspur (keine Pakete mehr) als "nicht
     * mehr frisch" gilt -- in der Zwischenzeit lief die andere, weiterlaufende
     * Spur ungebremst gegen den eingefrorenen Referenzwert und riss
     * knownGoodAVDelta auf ueber eine Sekunde. Zusaetzliche echte Zeitschranke
     * (Mikrosekunden-Monotonic-Clock statt time_t, dessen 1s-Aufloesung in den
     * ersten ~1,5s noch 10-15 Pakete haette durchrutschen lassen). */
    bool otherTrackFresh = (otherTrackLastGoodPts >= 0) &&
            ((totalPacketCounter - otherTrackPacketCounterAtLastGood) < OTHER_TRACK_FRESHNESS_LIMIT) &&
            ((nowUs - otherTrackMonoUsAtLastGood) < OTHER_TRACK_FRESHNESS_US);
    /* Nach dem Einfrieren (siehe BASELINE_LOCK_STABLE_PACKETS oben) zielt
     * jeder Relearn auf den festen baselineAVDelta statt auf den potenziell
     * weiter wandernden knownGoodAVDelta -- durchbricht die Ratschen-
     * Rueckkopplung. */
    int64_t effectiveAVDelta = baselineAVDeltaLocked ? baselineAVDelta : knownGoodAVDelta;
    int64_t crossTarget = otherTrackLastGoodPts + (isAudio ? effectiveAVDelta : -effectiveAVDelta);

    int i;
    for (i = 0; i < cacheSize; i++)
    {
        if (cache[i].learned && cache[i].streamPtr == streamPtr)
        {
            int64_t corrected = applyPtsOffset(rawPts, cache[i].offset);
            bool needRelearn = false;
            if (isAudio)
            {
                g_lastAudioOffsetUsed = cache[i].offset;
                g_haveLastAudioOffset = 1;
                g_audioSwitchInheritOffset = 0;
            }

            if (corrected == INVALID_PTS_VALUE)
            {
                /* Das rohe PTS war gueltig, aber mit dem gecachten Offset
                 * verrechnet ergibt sich ein negativer/unplausibler Wert (z.B.
                 * ein neuer Werbespot mit deutlich niedrigerer eigener
                 * Zeitbasis als der bisherige Offset erwartet). Ohne diesen
                 * Zweig wuerde die Sprungerkennung unten uebersprungen und
                 * dieser Pointer koennte sich dauerhaft in INVALID_PTS_VALUE
                 * festfahren. (Ursache eines am selben Tag beobachteten
                 * Freezes war laut Paket-Zaehler-Log allerdings ein reines
                 * CDN-Datenloch: null Video-Pakete ueber 141s, nicht falsch
                 * verrechnete Werte.) */
                needRelearn = (rawPts != INVALID_PTS_VALUE && *lastGoodPts >= 0);
            }
            else if (*lastGoodPts >= 0 && llabs(corrected - *lastGoodPts) > PTS_JUMP_RELEARN_THRESHOLD)
            {
                needRelearn = true;
            }

            if (needRelearn)
            {
                /* Kaskaden-Schutz: zu viele Relearns derselben Spur in zu
                 * kurzer Zeit deuten auf fortlaufend kaputte Rohzeitstempel
                 * hin (statt eines einzelnen echten Ad-Splice-Sprungs). In
                 * diesem Fall wird erzwungen auf Own-Anker umgeschaltet
                 * (keine weitere Drift, Position bleibt gepinnt) und trusted
                 * hart auf false gesetzt, damit die Gegenspur diesen
                 * verunglueckten Wert nicht per Cross-Anchor uebernimmt und
                 * das Ping-Pong sich nicht weiter hochschaukelt. */
                if ((nowUs - cache[i].lastRelearnMonoUs) < RELEARN_STORM_WINDOW_US)
                {
                    cache[i].recentRelearnCount++;
                }
                else
                {
                    cache[i].recentRelearnCount = 1;
                }
                cache[i].lastRelearnMonoUs = nowUs;
                bool relearnStorm = (cache[i].recentRelearnCount > RELEARN_STORM_THRESHOLD);

                /* otherTrackFresh entscheidet, ob target der Gegenspur folgt
                 * (cross) oder nur der eigenen Historie (own) -- trusted
                 * spiegelt exakt das wider, damit ein spaeterer Cross-Anchor
                 * der Gegenspur bzw. ein knownGoodAVDelta-Update nicht auf
                 * einem rein selbstreferenziellen Offset aufbaut. Zusaetzlich
                 * darf die eigene Spur nur dann auf die Gegenspur aufspringen,
                 * wenn sie selbst wirklich gestanden hat (ownTrackStalled,
                 * siehe TRACK_STALL_THRESHOLD_US) -- lief sie gerade noch
                 * durchgehend, bleibt ihre eigene, bis dahin synchrone
                 * Historie der verlaesslichere Anker (Folgenuebergang mit
                 * asymmetrischer Segment-Download-Verzoegerung). Eine
                 * zusaetzliche otherTrackTrusted-Huerde (kurz versucht,
                 * 2026-11-06) verhinderte dagegen nach einem echten
                 * mehrsekuendigen Stillstand gerade das schnelle gegenseitige
                 * Einrasten beider Spuren aufeinander (beobachtet: zwei Cross-
                 * Anchor-Relearns binnen 1s konvergieren von selbst auf einen
                 * ~200ms-Rest) und sorgte stattdessen fuer einen harten,
                 * mehrsekuendigen Versatz -- deshalb wieder entfernt. */
                bool ownTrackStalled = (*lastGoodPts < 0) ||
                        ((nowUs - *monoUsAtLastGoodPts) >= TRACK_STALL_THRESHOLD_US);
                bool useCrossAnchor = otherTrackFresh && !relearnStorm && ownTrackStalled;
                int64_t target = useCrossAnchor ? crossTarget : *lastGoodPts;
                int64_t newOffset = rawPts - target;
                cache[i].offset = newOffset;
                cache[i].trusted = useCrossAnchor;
                corrected = applyPtsOffset(rawPts, newOffset);
                g_avDeltaRelearnGrace = AV_DELTA_RELEARN_GRACE_PACKETS;
                baselineStableCount = 0;

                if (g_verbose_logging)
                {
                    FILE *plog = fopen("/tmp/exteplayer3_pts_offset.log", "a");
                    if (plog)
                    {
                        fprintf(plog, "%ld %s relearn (jump)%s stream=%p offset=%lld anchor=%s\n",
                                (long)time(NULL), trackTag, relearnStorm ? " STORM" : "",
                                streamPtr, (long long)newOffset,
                                useCrossAnchor ? "cross" : "own");
                        fclose(plog);
                    }
                }
            }
            if (corrected != INVALID_PTS_VALUE)
            {
                *lastGoodPts = corrected;
                *packetCounterAtLastGoodPts = totalPacketCounter;
                time_t now = time(NULL);
                bool resumedFromLongFreeze = (*wallClockAtLastGoodPts > 0) &&
                        ((now - *wallClockAtLastGoodPts) > AV_DELTA_FREEZE_GAP_SECONDS);
                *wallClockAtLastGoodPts = now;
                *monoUsAtLastGoodPts = nowUs;
                if (outTrusted)
                {
                    *outTrusted = cache[i].trusted;
                }
                if (otherTrackLastGoodPts >= 0)
                {
                    int64_t currentDelta = isAudio ? (corrected - otherTrackLastGoodPts)
                                                    : (otherTrackLastGoodPts - corrected);
                    /* Nur vertrauen, wenn die Gegenspur sowohl frisch ist ALS
                     * AUCH selbst zuletzt cross-verankert wurde -- sonst
                     * koennte ein waehrend eines Freezes der eigenen Spur nur
                     * gegen sich selbst gelernter Wert der Gegenspur unbemerkt
                     * in knownGoodAVDelta einsickern (siehe Kommentar an
                     * PtsOffsetCacheEntry_t.trusted). resumedFromLongFreeze
                     * faengt zusaetzlich den Fall ab, dass beide Spuren
                     * gleichzeitig lange standen (siehe feedAVDeltaSample).
                     * suppressDeltaLearning: bei lokalen Dateien (use_custom_io)
                     * spiegelt der gemessene Delta nur die VBV-Vorbefuellung
                     * des Muxers wider, nicht einen echten Versatz - siehe
                     * Aufrufstellen. */
                    if (!suppressDeltaLearning)
                    {
                        feedAVDeltaSample(currentDelta, otherTrackFresh, otherTrackFresh && otherTrackTrusted, resumedFromLongFreeze);
                    }
                }
            }
            return corrected;
        }
    }

    if (rawPts == INVALID_PTS_VALUE)
    {
        return INVALID_PTS_VALUE;
    }

    int64_t offset;
    bool usedCrossAnchorForNewSlot = otherTrackFresh;
    if (isAudio && g_audioSwitchInheritOffset && g_haveLastAudioOffset && *lastGoodPts >= 0)
    {
        offset = g_lastAudioOffsetUsed;
        g_audioSwitchInheritOffset = 0;
    }
    else if (*lastGoodPts >= 0)
    {
        /* Gleiche Absicherung wie oben im Relearn-Zweig (siehe
         * TRACK_STALL_THRESHOLD_US-Kommentar): neuer Stream-Pointer (z.B.
         * Renditionwechsel), aber die eigene Rolle hat bereits eine
         * Historie -- nur bei echtem eigenem Stillstand cross-ankern. */
        bool ownTrackStalled = (nowUs - *monoUsAtLastGoodPts) >= TRACK_STALL_THRESHOLD_US;
        usedCrossAnchorForNewSlot = otherTrackFresh && ownTrackStalled;
        int64_t target = usedCrossAnchorForNewSlot ? crossTarget : *lastGoodPts;
        offset = rawPts - target;
    }
    else
    {
        /* Erstes jemals gelerntes PTS dieser Spur in dieser Session (noch keine
         * eigene Kontinuitaet vorhanden) -- hier NIE auf die Gegenspur cross-
         * ankern, selbst wenn sie schon "frisch" ist. knownGoodAVDelta steht zu
         * Sessionbeginn noch auf dem Default 0, ein Cross-Anchor wuerde also
         * den tatsaechlichen, im Container gewollten Audio/Video-Versatz sofort
         * auf 0 zwingen und diesen Fehlwert ueber feedAVDeltaSample dauerhaft
         * festschreiben -- Stream lief danach permanent asynchron (beobachtet
         * bei einem Stream mit Referer-Header ueber StreamAnything, 2026-07-29).
         * Beide Spuren muessen ihren initialen Offset unabhaengig voneinander
         * aus dem eigenen rohen PTS lernen, um den nativen Versatz des
         * Containers zu erhalten. Der Cross-Anchor-Mechanismus bleibt fuer
         * seinen eigentlichen Zweck (Spur bekommt MITTEN im Stream einen neuen
         * Pointer, waehrend sie bereits Kontinuitaet hat) unveraendert aktiv --
         * das laeuft ueber den *lastGoodPts>=0-Zweig oben, nicht hier.
         *
         * Trotzdem soll die resultierende Position nicht den vollen rohen,
         * bei manchen Live-Streams wallclock-artigen PTS-Wert zeigen (z.B.
         * "Minuten seit dem letzten Reset des Webcam-Encoders"). Die zuerst
         * startende Spur setzt daher sessionBasePts einmalig auf ihren
         * eigenen rohen PTS, danach ziehen BEIDE Spuren bei ihrem jeweils
         * ersten Lernen denselben gemeinsamen Nullpunkt ab -- der natuerliche
         * A/V-Versatz bleibt dabei erhalten, nur die absolute Position
         * startet nahe 0 statt bei einem verwirrenden Fantasiewert.
         *
         * Ausnahme (siehe PTS_EPOCH_MISMATCH_THRESHOLD oben): liegt die
         * eigene rohe PTS mehr als 5s von sessionBasePts entfernt, handelt
         * es sich nicht um einen "natuerlichen" A/V-Versatz, sondern um
         * einen kaputten Encoder, der dieser Spur eine komplett andere
         * Zeitepoche gibt. In diesem Fall bekommt die Spur statt des
         * gemeinsamen Nullpunkts ihren EIGENEN rohen PTS als Referenz --
         * genau wie die allererste Spur der Session (siehe oben). Ein
         * Ankoppeln an otherTrackLastGoodPts (so der erste Versuch, 2026-11-07)
         * waere falsch: das ist keine feste Position, sondern der bereits
         * gelaufene Stand der Gegenspur zum Zeitpunkt des Ankommens dieser
         * Spur -- bei HLS laeuft die zuerst gestartete Spur durchs
         * Segment-Vorab-Puffern oft schon mehrere Sekunden voraus, bevor die
         * zweite Spur ueberhaupt ihr erstes Paket bekommt (beobachtet:
         * 14s Versatz bei 4s/6s-Segmenten und 3 vorgepufferten Segmenten),
         * wodurch die zweite Spur genau um diesen Vorlauf verzoegert
         * startete, statt synchron bei 0. */
        if (sessionBasePts && *sessionBasePts < 0)
        {
            *sessionBasePts = rawPts;
        }
        int64_t base = sessionBasePts ? *sessionBasePts : 0;
        /* Nach einem echten Nutzer-Seek wird dieser Zweig absichtlich erneut
         * durchlaufen (lastGoodPts/Cache wurden dafuer zurueckgesetzt), damit
         * die neue Position ehrlich uebernommen wird. Der Abstand zu
         * sessionBasePts ist dabei naturgemaess > 5s (das ist ja der Zweck
         * eines Sprungs) - ohne diese Ausnahme griff hier faelschlich
         * derselbe Epochen-Mismatch-Zweig wie bei einem echten kaputten
         * Encoder und zog die Position bei jedem Seek > 5s zurueck auf ~0:
         * ein Sprung in einer lokalen Datei landete dadurch immer wieder
         * nahe der alten Stelle statt am Ziel. */
        if (justSeeked && *justSeeked)
        {
            offset = base;
            *justSeeked = false;
        }
        else if (llabs(rawPts - base) > PTS_EPOCH_MISMATCH_THRESHOLD)
        {
            offset = rawPts;
        }
        else
        {
            offset = base;
        }
    }
    int slot = *nextSlot;
    cache[slot].streamPtr = streamPtr;
    cache[slot].offset = offset;
    cache[slot].learned = 1;
    /* usedCrossAnchorForNewSlot spiegelt wider, ob oben tatsaechlich
     * cross oder own/0 verwendet wurde -- siehe Kommentar an
     * PtsOffsetCacheEntry_t.trusted. Im *lastGoodPts>=0-Zweig entspricht das
     * seit TRACK_STALL_THRESHOLD_US nicht mehr nur otherTrackFresh (siehe
     * dort), in den beiden anderen Zweigen unveraendert otherTrackFresh. */
    cache[slot].trusted = usedCrossAnchorForNewSlot;
    /* Dieser Ring-Buffer-Slot kann einen alten, voellig unrelated
     * Stream-Pointer wiederverwenden -- dessen Kaskaden-Zaehler (siehe
     * PtsOffsetCacheEntry_t.recentRelearnCount) darf hier nicht nachwirken. */
    cache[slot].lastRelearnMonoUs = 0;
    cache[slot].recentRelearnCount = 0;
    *nextSlot = (slot + 1) % cacheSize;
    /* Ein komplett neuer Stream-Pointer (z.B. neuer Werbespot mit eigener
     * Rendition) braucht dieselbe Einschwingphase wie ein Relearn, siehe
     * AV_DELTA_RELEARN_GRACE_PACKETS oben. */
    g_avDeltaRelearnGrace = AV_DELTA_RELEARN_GRACE_PACKETS;
    baselineStableCount = 0;

    if (g_verbose_logging)
    {
        FILE *plog = fopen("/tmp/exteplayer3_pts_offset.log", "a");
        if (plog)
        {
            fprintf(plog, "%ld %s learn stream=%p offset=%lld anchor=%s\n",
                    (long)time(NULL), trackTag, streamPtr, (long long)offset,
                    (*lastGoodPts < 0 && otherTrackFresh) ? "cross" : "own");
            fclose(plog);
        }
    }

    int64_t corrected = applyPtsOffset(rawPts, offset);
    if (corrected != INVALID_PTS_VALUE)
    {
        *lastGoodPts = corrected;
        *packetCounterAtLastGoodPts = totalPacketCounter;
        time_t now = time(NULL);
        bool resumedFromLongFreeze = (*wallClockAtLastGoodPts > 0) &&
                ((now - *wallClockAtLastGoodPts) > AV_DELTA_FREEZE_GAP_SECONDS);
        *wallClockAtLastGoodPts = now;
        *monoUsAtLastGoodPts = nowUs;
        if (outTrusted)
        {
            *outTrusted = cache[slot].trusted;
        }
        if (otherTrackLastGoodPts >= 0)
        {
            int64_t currentDelta = isAudio ? (corrected - otherTrackLastGoodPts)
                                            : (otherTrackLastGoodPts - corrected);
            if (!suppressDeltaLearning)
            {
                feedAVDeltaSample(currentDelta, otherTrackFresh, otherTrackFresh && otherTrackTrusted, resumedFromLongFreeze);
            }
        }
    }
    return corrected;
}

/* Reine Anwendung eines bereits gelernten Offsets, ohne selbst zu lernen -
 * fuer DTS und abgeleitete Zeitstempel, die denselben Offset wie der
 * zugehoerige PTS derselben Spur/desselben Pointers verwenden muessen. */
static int64_t lookupCachedPtsOffset(PtsOffsetCacheEntry_t *cache, int cacheSize, void *streamPtr, int64_t rawPts)
{
    int i;
    for (i = 0; i < cacheSize; i++)
    {
        if (cache[i].learned && cache[i].streamPtr == streamPtr)
        {
            return applyPtsOffset(rawPts, cache[i].offset);
        }
    }
    return INVALID_PTS_VALUE;
}

/* search for metatdata in context and stream
 * and map it to our metadata.
 */

static char* searchMeta(void * metadata, char* ourTag)
{
#if LIBAVCODEC_VERSION_MAJOR < 54
   AVMetadataTag *tag = NULL;
#else
   AVDictionaryEntry *tag = NULL;
#endif
   int i = 0;

   while (metadata_map[i] != NULL)
   {
      if (strcmp(ourTag, metadata_map[i]) == 0)
      {
#if LIBAVCODEC_VERSION_MAJOR < 54
          while ((tag = av_metadata_get(metadata, "", tag, AV_METADATA_IGNORE_SUFFIX)))
#else
          while ((tag = av_dict_get(metadata, "", tag, AV_DICT_IGNORE_SUFFIX)))
#endif
          {
              if (strcmp(tag->key, metadata_map[ i + 1 ]) == 0)
              {
                  return tag->value;
              }
          }
      }
      i++;
   }

   return NULL;
}

/* Webradio-/Stream-Metadaten (Titel/Interpret) fuer iRdsDecoder in serviceapp,
 * Zwei unabhaengige Quellen:
 * 1. ICY-StreamTitle (Shoutcast/Icecast): FFmpeg selbst verbindet die von
 *    http.c bei jedem icy_metaint-Intervall aktualisierte "icy_metadata_packet"-
 *    AVOption NICHT automatisch mit avContext->metadata/event_flags - deshalb
 *    hier direkt per av_opt_get() mit AV_OPT_SEARCH_CHILDREN vom zugrunde
 *    liegenden AVIOContext/URLContext abgefragt (offizielle, dokumentierte
 *    libavutil-API, kein FFmpeg-Patch noetig, live gegen einen echten Icecast-
 *    Stream verifiziert).
 * 2. Generische Metadaten (HLS/DASH ID3 TIT2/TPE1, MOV-Tags): FFmpeg setzt
 *    dafuer bereits event_flags |= AVFMT_EVENT_FLAG_METADATA_UPDATED. */
static char lastIcyMetadata[512] = "";
static char lastMetaTitle[256] = "";
static char lastMetaArtist[256] = "";

static char *jsonEscapeMeta(const char *str)
{
    static char tmp[600];
    char *ptr1 = tmp;
    const char *ptr2 = str;
    while (*ptr2 != '\0' && (ptr1 - tmp) < (int)sizeof(tmp) - 2)
    {
        switch (*ptr2)
        {
        case '"':
        case '\\':
            *ptr1++ = '\\';
            *ptr1++ = *ptr2;
            break;
        case '\n':
        case '\r':
        case '\t':
            /* Zeilenumbrueche/Tabs in Metadaten sind unueblich, aber
             * sicherheitshalber wie im vorhandenen Subtitle-Escaper
             * behandeln statt rohe Kontrollzeichen ins JSON zu schreiben. */
            *ptr1++ = ' ';
            break;
        default:
            *ptr1++ = *ptr2;
            break;
        }
        ++ptr2;
    }
    *ptr1 = '\0';
    return tmp;
}

static void sendMetadataUpdate(const char *radiotext, const char *title, const char *artist)
{
    /* jsonEscapeMeta() gibt einen Zeiger auf einen einzigen gemeinsamen
     * statischen Puffer zurueck - werden alle drei Aufrufe direkt als
     * Argumente in EINEM E2iSendMsg()-Aufruf verschachtelt, ist die
     * Auswertungsreihenfolge in C unspezifiziert und alle drei %s landen
     * am Ende beim selben (zuletzt geschriebenen) Puffer-Inhalt. Deshalb
     * hier nacheinander in eigene lokale Puffer kopieren. */
    char escRt[600], escTitle[600], escArtist[600];
    strncpy(escRt, jsonEscapeMeta(radiotext ? radiotext : ""), sizeof(escRt) - 1);
    escRt[sizeof(escRt) - 1] = '\0';
    strncpy(escTitle, jsonEscapeMeta(title ? title : ""), sizeof(escTitle) - 1);
    escTitle[sizeof(escTitle) - 1] = '\0';
    strncpy(escArtist, jsonEscapeMeta(artist ? artist : ""), sizeof(escArtist) - 1);
    escArtist[sizeof(escArtist) - 1] = '\0';

    E2iSendMsg("{\"m_t\":{\"rt\":\"%s\",\"t\":\"%s\",\"a\":\"%s\"}}\n", escRt, escTitle, escArtist);
}

static void checkStreamMetadataUpdate(AVFormatContext *avContext)
{
    if (!avContext)
        return;

    /* Wenn eine Videospur existiert, handelt es sich um ein Video oder TV:
     * Header-Tags wie "title" sind kein Webradio-Radiotext. */
    for (unsigned int i = 0; i < avContext->nb_streams; i++)
    {
        if (get_codecpar(avContext->streams[i])->codec_type == AVMEDIA_TYPE_VIDEO &&
            !(avContext->streams[i]->disposition & AV_DISPOSITION_ATTACHED_PIC))
            return;
    }

    /* Quelle 1: ICY StreamTitle (Shoutcast/Icecast) */
    if (avContext->pb)
    {
        uint8_t *icyPacket = NULL;
        if (av_opt_get(avContext->pb, "icy_metadata_packet", AV_OPT_SEARCH_CHILDREN, &icyPacket) >= 0 && icyPacket)
        {
            if (icyPacket[0] != '\0' && strcmp((char *)icyPacket, lastIcyMetadata) != 0)
            {
                strncpy(lastIcyMetadata, (char *)icyPacket, sizeof(lastIcyMetadata) - 1);
                lastIcyMetadata[sizeof(lastIcyMetadata) - 1] = '\0';

                /* Format: StreamTitle='Interpret - Titel';StreamUrl='...'; */
                char *titleStart = strstr((char *)icyPacket, "StreamTitle='");
                if (titleStart)
                {
                    titleStart += strlen("StreamTitle='");
                    char *titleEnd = strstr(titleStart, "';");
                    if (titleEnd)
                    {
                        char fullTitle[400];
                        size_t len = titleEnd - titleStart;
                        if (len >= sizeof(fullTitle))
                            len = sizeof(fullTitle) - 1;
                        memcpy(fullTitle, titleStart, len);
                        fullTitle[len] = '\0';

                        char *sep = strstr(fullTitle, " - ");
                        if (sep)
                        {
                            /* fullTitle enthaelt den kompletten "Interpret -
                             * Titel"-String, der auch unveraendert als
                             * radiotext gesendet werden soll - deshalb erst
                             * die Kopie fuer den Interpret-Teil abtrennen,
                             * fullTitle selbst bleibt fuer radiotext intakt. */
                            char artist[400];
                            size_t artistLen = sep - fullTitle;
                            if (artistLen >= sizeof(artist))
                                artistLen = sizeof(artist) - 1;
                            memcpy(artist, fullTitle, artistLen);
                            artist[artistLen] = '\0';
                            sendMetadataUpdate(fullTitle, sep + 3, artist);
                        }
                        else
                        {
                            sendMetadataUpdate(fullTitle, fullTitle, "");
                        }
                    }
                }
            }
            av_free(icyPacket);
            return; /* ICY hat Vorrang, Prio 2 nur wenn kein ICY vorhanden */
        }
    }

    /* Quelle 2: generische Metadaten (HLS/DASH ID3, MOV-Tags) */
    if (avContext->event_flags & AVFMT_EVENT_FLAG_METADATA_UPDATED)
    {
        AVDictionaryEntry *tagTitle = av_dict_get(avContext->metadata, "title", NULL, 0);
        if (!tagTitle)
            tagTitle = av_dict_get(avContext->metadata, "TIT2", NULL, 0);
        AVDictionaryEntry *tagArtist = av_dict_get(avContext->metadata, "artist", NULL, 0);
        if (!tagArtist)
            tagArtist = av_dict_get(avContext->metadata, "TPE1", NULL, 0);

        const char *newTitle = tagTitle ? tagTitle->value : "";
        const char *newArtist = tagArtist ? tagArtist->value : "";

        if (strcmp(newTitle, lastMetaTitle) != 0 || strcmp(newArtist, lastMetaArtist) != 0)
        {
            strncpy(lastMetaTitle, newTitle, sizeof(lastMetaTitle) - 1);
            lastMetaTitle[sizeof(lastMetaTitle) - 1] = '\0';
            strncpy(lastMetaArtist, newArtist, sizeof(lastMetaArtist) - 1);
            lastMetaArtist[sizeof(lastMetaArtist) - 1] = '\0';

            if (newTitle[0] != '\0' || newArtist[0] != '\0')
            {
                char radiotext[512];
                if (newArtist[0] != '\0' && newTitle[0] != '\0')
                    snprintf(radiotext, sizeof(radiotext), "%s - %s", newArtist, newTitle);
                else
                    snprintf(radiotext, sizeof(radiotext), "%s%s", newArtist, newTitle);
                sendMetadataUpdate(radiotext, newTitle, newArtist);
            }
        }
        avContext->event_flags &= ~AVFMT_EVENT_FLAG_METADATA_UPDATED;
    }
}

/* Live-Sync-Start-Pufferhalt (portiert aus skyjet18/exteplayer3 v185,
 * urspruenglich von Blacker91s exteplayer3-dreamos-Fork fuer Dreambox: bei
 * Live-TS z.B. Tvheadend kann Ton dem Bild anfangs >1s hinterherhinken,
 * manche Hardware-Decoder verwerfen ihn dann dauerhaft als "zu spaet").
 * Haelt die Bildausgabe beim Start kurz an, bis genug Ton gepuffert ist, und
 * beobachtet den Tonpuffer danach weiter. Bewusst als Opt-in portiert
 * (anders als upstream Default-an): EP3_LIVE_SYNC=1 aktiviert es (per
 * CLI-Flag -y oder direkt per Umgebungsvariable), ohne das bleibt das
 * bisherige Zapping-Verhalten unveraendert. */
/* 0 noch nicht gestartet, 1 haelt, 2 fertig/aus; wird vom Play-Thread (ueber
 * ls_on_video()) und von ls_thread selbst gelesen/geschrieben, deshalb immer
 * per Atomic statt nur volatile (volatile allein garantiert keine
 * Memory-Order zwischen den Threads auf ARM/MIPS). */
static int              ls_state  = 0;
/* Vom Demuxer geschrieben, von ls_thread gelesen: 64-Bit-Zugriff ist auf
 * 32-Bit-ARM/MIPS nicht atomar, daher per Mutex geschuetzt (skyjet18 f48e1ed). */
static pthread_mutex_t  ls_pts_mutex = PTHREAD_MUTEX_INITIALIZER;
static int64_t          ls_last_v = INVALID_PTS_VALUE;
static int64_t          ls_last_a = INVALID_PTS_VALUE;

static void ls_set_pts(int64_t *dst, int64_t pts)
{
    pthread_mutex_lock(&ls_pts_mutex);
    *dst = pts;
    pthread_mutex_unlock(&ls_pts_mutex);
}

static int64_t ls_get_pts(const int64_t *src)
{
    int64_t pts;
    pthread_mutex_lock(&ls_pts_mutex);
    pts = *src;
    pthread_mutex_unlock(&ls_pts_mutex);
    return pts;
}
/* ls_thread wird vom Play-Thread in ls_on_video() gestartet und von ihm vor
 * seinem eigenen Ende gejoint (siehe FFMPEGThread()-Ende): dadurch friert
 * container_ffmpeg_stop() main()s free(g_player) erst, wenn ls_thread nicht
 * mehr auf context->playback zugreift (sonst Use-After-Free, von
 * AddressSanitizer upstream gefunden). Nur vom Play-Thread angefasst. */
static pthread_t        ls_tid;
static int              ls_tid_valid = 0;

static inline int ls_get_state(void)
{
    return __atomic_load_n(&ls_state, __ATOMIC_ACQUIRE);
}

static inline void ls_put_state(int state)
{
    __atomic_store_n(&ls_state, state, __ATOMIC_RELEASE);
}

static int64_t ls_now_ms(void)
{
    /* clock_gettime() direkt vermeiden (siehe Kommentar weiter unten bei
     * nowUsForGapCheck/av_gettime_relative(): der rohe glibc-Compat-Syscall
     * schreibt auf dieser Architektur nur den alten 8-Byte-timespec, die
     * oberen 4 Byte von tv_sec werden mit den Nanosekunden ueberschrieben). */
    return av_gettime_relative() / 1000;
}

static void *ls_thread(void *arg)
{
    Context_t *context = (Context_t *)arg;
    int64_t t0 = ls_now_ms(), maxgap = 0, need = -1;
    const char *menv = getenv("EP3_LIVE_SYNC_MARGIN");
    int64_t margin = menv ? atoi(menv) : 400;
    while (ls_get_state() == 1 && context->playback && context->playback->isPlaying)
    {
        int64_t el = ls_now_ms() - t0;
        int64_t last_v = ls_get_pts(&ls_last_v);
        int64_t last_a = ls_get_pts(&ls_last_a);
        need = -1;
        if (last_v != INVALID_PTS_VALUE && last_a != INVALID_PTS_VALUE)
        {
            int64_t gap = (last_v - last_a) / 90;
            if (gap > maxgap) maxgap = gap;
            need = maxgap > 200 ? maxgap + margin : 0;
            if (need > 3000) need = 3000;
        }
        else if (el >= 2000)
            need = 0;                     /* kein Ton gesehen: Bild nicht aufhalten */
        if ((need >= 0 && el >= need) || el >= 3500)
            break;
        usleep(50000);
    }
    if (ls_get_state() == 1)
    {
        ls_put_state(2);
        if (context->playback && context->playback->isPlaying && !context->playback->isPaused)
            context->output->Command(context, OUTPUT_CONTINUE, NULL);
        printf("{\"log\":\"live sync: audio gap %lld ms, held %lld ms\"}\n", (long long)maxgap, (long long)(ls_now_ms() - t0));
        fflush(stdout);
    }
    else
        return NULL;

    /* Puffer danach weiter beobachten: faellt der im Decoder gepufferte Ton
     * aus (kaeme nach seiner Praesentationszeit und wuerde fuer den Rest des
     * Kanals verworfen), Bild kurz anhalten bis wieder genug Ton da ist.
     * EP3_LIVE_SYNC_WATCH=0 deaktiviert das. */
    const char *env = getenv("EP3_LIVE_SYNC_WATCH");
    if (env && env[0] == '0')
        return NULL;
    int low = 0;
    int64_t last_resync = 0;
    while (context->playback && context->playback->isPlaying)
    {
        usleep(250000);
        int64_t last_a = ls_get_pts(&ls_last_a);
        if (context->playback->isPaused || last_a == INVALID_PTS_VALUE)
        {
            low = 0;
            continue;
        }
        unsigned long long int cur = 0;
        if (context->output->Command(context, OUTPUT_PTS, &cur) != 0 || cur == 0)
            continue;
        int64_t d = (last_a - (int64_t)cur) & 0x1FFFFFFFFLL;
        if (d >= 0x100000000LL)
            d -= 0x200000000LL;
        int64_t slack = d / 90;
        if (slack < -10000 || slack > 30000)    /* Diskontinuitaet, kein Pufferstand */
        {
            low = 0;
            continue;
        }
        low = slack < 150 ? low + 1 : 0;
        if (low < 2 || ls_now_ms() - last_resync < 5000)
            continue;
        /* bis ca. 1s Ton-Vorlauf vor dem Bild anhalten */
        int64_t t1 = ls_now_ms();
        context->output->Command(context, OUTPUT_PAUSE, NULL);
        while (context->playback && context->playback->isPlaying && !context->playback->isPaused &&
               ls_now_ms() - t1 < 3000)
        {
            int64_t dd = (ls_get_pts(&ls_last_a) - (int64_t)cur) & 0x1FFFFFFFFLL;
            if (dd >= 0x100000000LL)
                dd -= 0x200000000LL;
            if (dd / 90 >= 1000)
                break;
            usleep(50000);
        }
        if (context->playback && context->playback->isPlaying && !context->playback->isPaused)
            context->output->Command(context, OUTPUT_CONTINUE, NULL);
        last_resync = ls_now_ms();
        low = 0;
        printf("{\"log\":\"live sync: audio ran out (%lld ms), held %lld ms\"}\n", (long long)slack, (long long)(last_resync - t1));
        fflush(stdout);
    }
    return NULL;
}

static void ls_on_video(Context_t *context, int64_t pts)
{
    if (pts != INVALID_PTS_VALUE) ls_set_pts(&ls_last_v, pts);
    if (ls_get_state() != 0) return;
    const char *env = getenv("EP3_LIVE_SYNC");
    if (!(env && env[0] == '1') || !avContextTab[0] ||
        (avContextTab[0]->duration != AV_NOPTS_VALUE && avContextTab[0]->duration > 0))
    {
        ls_put_state(2);
        return;
    }
    ls_put_state(1);
    context->output->Command(context, OUTPUT_PAUSE, NULL);
    pthread_attr_t at; pthread_attr_init(&at);
    /* joinable (nicht detached): der Play-Thread joint ls_tid vor seinem
     * eigenen Ende (siehe FFMPEGThread()-Ende), sonst koennte ls_thread nach
     * main()s free(g_player) noch auf context->playback zugreifen. */
    if (pthread_create(&ls_tid, &at, ls_thread, context) != 0)
    {
        ls_put_state(2);
        context->output->Command(context, OUTPUT_CONTINUE, NULL);
    }
    else
    {
        ls_tid_valid = 1;
    }
    pthread_attr_destroy(&at);
}

/* ************************************************************************
 * Live-Kanalzahl fuer Passthrough-Audio (AC-3, E-AC-3, ADTS AAC) und
 * Software-Decode-Frames (skyjet18 fa1e1ce + 61472a9).
 * AVCodecParameters behaelt bei kurzem Probe oft 0 Kanale oder bei
 * Live-Sendern den Startwert trotz 5.1/2.0-Wechsel in der Werbung.
 * ************************************************************************ */
typedef struct {
    const uint8_t *data;
    size_t         size;
    size_t         bitpos;
    int            ok;
} eac3_bits_t;

static uint32_t eac3_bits_read(eac3_bits_t *br, unsigned int n)
{
    uint32_t value = 0;

    if (!br->ok || n > br->size * 8 - br->bitpos)
    {
        br->ok = 0;
        return 0;
    }
    while (n--)
    {
        value = (value << 1) | ((br->data[br->bitpos >> 3] >> (7 - (br->bitpos & 7))) & 1);
        ++br->bitpos;
    }
    return value;
}

static void eac3_bits_skip(eac3_bits_t *br, unsigned int n)
{
    if (!br->ok || n > br->size * 8 - br->bitpos)
        br->ok = 0;
    else
        br->bitpos += n;
}

/* Groesse eines AC-3 Syncframes (bsid <= 10), 0 wenn ungueltig */
static unsigned int ac3_core_frame_size(const uint8_t *data, size_t size)
{
    static const unsigned int bitrates[19] = {
        32, 40, 48, 56, 64, 80, 96, 112, 128, 160,
        192, 224, 256, 320, 384, 448, 512, 576, 640
    };
    unsigned int fscod, frame_size_code, bitrate;

    if (size < 7 || data[0] != 0x0b || data[1] != 0x77)
        return 0;

    fscod           = data[4] >> 6;
    frame_size_code = data[4] & 0x3f;
    if ((data[5] >> 3) > 10 || fscod == 3 || frame_size_code > 37)
        return 0;

    bitrate = bitrates[frame_size_code >> 1];
    switch (fscod)
    {
        case 0:  return bitrate * 4;
        case 1:  return (((bitrate * 320) / 147) + (frame_size_code & 1)) * 2;
        case 2:  return bitrate * 6;
        default: return 0;
    }
}

/* AC-3 (bsid <= 10) Syncframe: acmod und lfeon aus dem BSI, 1 wenn gueltig */
static int ac3_frame_acmod(const uint8_t *data, size_t size, unsigned int *acmod, unsigned int *lfeon)
{
    eac3_bits_t br = { data, size, 0, 1 };
    unsigned int bsid;

    if (!data || size < 8 || data[0] != 0x0b || data[1] != 0x77)
        return 0;
    eac3_bits_skip(&br, 16 + 16 + 2 + 6);       /* syncword, crc1, fscod, frmsizecod */
    bsid   = eac3_bits_read(&br, 5);
    eac3_bits_skip(&br, 3);                     /* bsmod */
    *acmod = eac3_bits_read(&br, 3);
    if (!br.ok || bsid > 10)
        return 0;
    if ((*acmod & 1) && *acmod != 1)
        eac3_bits_skip(&br, 2);                 /* cmixlev */
    if (*acmod & 4)
        eac3_bits_skip(&br, 2);                 /* surmixlev */
    if (*acmod == 2)
        eac3_bits_skip(&br, 2);                 /* dsurmod */
    *lfeon = eac3_bits_read(&br, 1);
    return br.ok;
}

/* E-AC-3 Lautsprecherpositionen nach ETSI TS 102 366 E.1.3.1.8 */
#define EAC3_LOC(n) (1u << (15 - (n)))
#define EAC3_LOC_PAIRS (EAC3_LOC(5) | EAC3_LOC(6) | EAC3_LOC(9) | EAC3_LOC(10) | EAC3_LOC(11) | EAC3_LOC(13))

static unsigned int eac3_acmod_locations(unsigned int acmod, unsigned int lfeon)
{
    static const unsigned int loc[8] = {
        EAC3_LOC(0) | EAC3_LOC(2),                                            /* 1+1 */
        EAC3_LOC(1),                                                          /* 1/0 */
        EAC3_LOC(0) | EAC3_LOC(2),                                            /* 2/0 */
        EAC3_LOC(0) | EAC3_LOC(1) | EAC3_LOC(2),                              /* 3/0 */
        EAC3_LOC(0) | EAC3_LOC(2) | EAC3_LOC(7),                              /* 2/1 */
        EAC3_LOC(0) | EAC3_LOC(1) | EAC3_LOC(2) | EAC3_LOC(7),                /* 3/1 */
        EAC3_LOC(0) | EAC3_LOC(2) | EAC3_LOC(3) | EAC3_LOC(4),                /* 2/2 */
        EAC3_LOC(0) | EAC3_LOC(1) | EAC3_LOC(2) | EAC3_LOC(3) | EAC3_LOC(4),  /* 3/2 */
    };
    return loc[acmod & 7] | (lfeon ? EAC3_LOC(15) : 0);
}

static unsigned int eac3_locations_channels(unsigned int locations)
{
    unsigned int n = 0, bit;

    for (bit = 0; bit < 16; bit++)
        if (locations & (1u << bit))
            n += (EAC3_LOC_PAIRS & (1u << bit)) ? 2 : 1;
    return n;
}

/* E-AC-3 Syncframe-Header: 1 = Independent Substream 0, 2 = Dependent mit chanmap, 0 = sonst */
static int eac3_frame_locations(const uint8_t *data, size_t size, unsigned int *frame_size, unsigned int *locations)
{
    eac3_bits_t br = { data, size, 0, 1 };
    unsigned int frame_type, substreamid, sr_code, rate_or_blocks, acmod, lfeon, bsid, i;

    *frame_size = 0;
    *locations = 0;
    if (!data || size < 7 || eac3_bits_read(&br, 16) != 0x0b77)
        return 0;
    frame_type     = eac3_bits_read(&br, 2);
    substreamid    = eac3_bits_read(&br, 3);
    *frame_size    = (eac3_bits_read(&br, 11) + 1) << 1;
    sr_code        = eac3_bits_read(&br, 2);
    rate_or_blocks = eac3_bits_read(&br, 2);    /* fscod2 oder numblkscod */
    acmod          = eac3_bits_read(&br, 3);
    lfeon          = eac3_bits_read(&br, 1);
    bsid           = eac3_bits_read(&br, 5);
    if (!br.ok || frame_type == 3 || bsid <= 10 || bsid > 16 || (sr_code == 3 && rate_or_blocks == 3))
    {
        *frame_size = 0;
        return 0;
    }
    if (substreamid != 0)
        return 0;
    if (frame_type != 1)
    {
        *locations = eac3_acmod_locations(acmod, lfeon);
        return 1;
    }
    for (i = 0; i < (acmod ? 1U : 2U); ++i)
    {
        eac3_bits_skip(&br, 5);                 /* dialnorm */
        if (eac3_bits_read(&br, 1))
            eac3_bits_skip(&br, 8);             /* compr */
    }
    if (eac3_bits_read(&br, 1) && br.ok)        /* chanmape */
    {
        *locations = eac3_bits_read(&br, 16);
        if (br.ok)
            return 2;
    }
    *locations = 0;
    return 0;
}

static unsigned int ac3_packet_channels(const uint8_t *data, size_t size)
{
    size_t offset = 0;
    unsigned int frame, locations = 0;
    int have_independent = 0;

    for (frame = 0; frame < 8 && offset + 8 <= size; ++frame)
    {
        const uint8_t *d = data + offset;
        unsigned int frame_size = 0, loc = 0, acmod = 0, lfeon = 0;
        int type;

        if (d[0] != 0x0b || d[1] != 0x77)
            break;
        if ((d[5] >> 3) <= 10)
        {
            if (!have_independent && ac3_frame_acmod(d, size - offset, &acmod, &lfeon))
            {
                locations = eac3_acmod_locations(acmod, lfeon);
                have_independent = 1;
            }
            frame_size = ac3_core_frame_size(d, size - offset);
        }
        else
        {
            type = eac3_frame_locations(d, size - offset, &frame_size, &loc);
            if (type == 1 && !have_independent)
            {
                locations = loc;
                have_independent = 1;
            }
            else if (type == 2 && have_independent)
            {
                locations |= loc;
            }
        }
        if (!frame_size || frame_size > size - offset)
            break;
        offset += frame_size;
    }
    return have_independent ? eac3_locations_channels(locations) : 0;
}

/* ADTS AAC: channel_configuration; 0 (PCE) = unbekannt */
static unsigned int adts_packet_channels(const uint8_t *data, size_t size)
{
    unsigned int config;

    if (!data || size < 7 || data[0] != 0xFF || (data[1] & 0xF6) != 0xF0)
        return 0;
    config = ((data[2] & 0x01) << 2) | (data[3] >> 6);
    if (config >= 1 && config <= 6)
        return config;
    return config == 7 ? 8 : 0;
}

#define AUDIO_HEADER_CHANNELS_CONFIRM 3

static pthread_mutex_t audio_live_mutex    = PTHREAD_MUTEX_INITIALIZER;
static int32_t         audio_live_track_id = -1;
static int             audio_live_channels = 0;
static int             audio_live_gen      = 0;

/* Nur vom Play-Thread (FFMPEGThread) genutzt: schneller Schattenvergleich
 * ohne Lock und 3-Paket-Entprellung gegen einzelne defekte Frames. */
static int32_t      audio_live_last_tid    = -1;
static int          audio_live_last_ch     = 0;
static int32_t      audio_header_track_id  = -1;
static unsigned int audio_header_candidate = 0;
static unsigned int audio_header_count     = 0;

static void audio_live_reset(void)
{
    pthread_mutex_lock(&audio_live_mutex);
    audio_live_track_id = -1;
    audio_live_channels = 0;
    pthread_mutex_unlock(&audio_live_mutex);
    audio_live_last_tid    = -1;
    audio_live_last_ch     = 0;
    audio_header_track_id  = -1;
    audio_header_candidate = 0;
    audio_header_count     = 0;
}

int container_ffmpeg_audio_info_gen(void)
{
    int gen;
    pthread_mutex_lock(&audio_live_mutex);
    gen = audio_live_gen;
    pthread_mutex_unlock(&audio_live_mutex);
    return gen;
}

int container_ffmpeg_audio_live_channels(int32_t track_id)
{
    int ch = 0;
    pthread_mutex_lock(&audio_live_mutex);
    if (track_id == audio_live_track_id && audio_live_channels > 0)
        ch = audio_live_channels;
    pthread_mutex_unlock(&audio_live_mutex);
    return ch;
}

static void audio_live_frame(int32_t track_id, int channels, int initial_channels)
{
    int old_ch;
    int32_t old_tid;

    if (channels <= 0)
        return;
    if (track_id == audio_live_last_tid && channels == audio_live_last_ch)
        return;

    pthread_mutex_lock(&audio_live_mutex);
    old_tid = audio_live_track_id;
    old_ch  = audio_live_channels;
    audio_live_track_id = track_id;
    audio_live_channels = channels;
    /* Generation nur hochzaehlen, wenn sich die Kanalzahl gegenueber dem
     * zuletzt gemeldeten Wert (oder bei Erstbeobachtung gegenueber den
     * Codec-Parametern) tatsaechlich geaendert hat - vermeidet doppeltes a_c
     * beim normalen Start. */
    if ((old_tid != track_id && channels != initial_channels) ||
        (old_tid == track_id && channels != old_ch))
    {
        ++audio_live_gen;
    }
    pthread_mutex_unlock(&audio_live_mutex);

    audio_live_last_tid = track_id;
    audio_live_last_ch  = channels;
    ffmpeg_printf(10, "audio track %d: %d channels (before: %d, initial: %d)\n",
                  (int)track_id, channels, old_ch, initial_channels);
}

static void audio_live_header_channels(int32_t track_id, AVStream *stream, int initial_channels,
                                       const uint8_t *data, size_t size)
{
    const int codec_id = (int)get_codecpar(stream)->codec_id;
    unsigned int channels = 0;

    if (codec_id == AV_CODEC_ID_AC3 || codec_id == AV_CODEC_ID_EAC3)
        channels = ac3_packet_channels(data, size);
    else if (codec_id == AV_CODEC_ID_AAC)
        channels = adts_packet_channels(data, size);

    if (track_id != audio_header_track_id)
    {
        audio_header_track_id  = track_id;
        audio_header_candidate = 0;
        audio_header_count     = 0;
    }
    if (!channels)
        return;

    if (channels == audio_header_candidate)
    {
        if (audio_header_count < AUDIO_HEADER_CHANNELS_CONFIRM)
            ++audio_header_count;
    }
    else
    {
        audio_header_candidate = channels;
        audio_header_count     = 1;
    }
    if (audio_header_count >= AUDIO_HEADER_CHANNELS_CONFIRM)
        audio_live_frame(track_id, (int)channels, initial_channels);
}

/* ************************************************************************ */
/* Audio transcoding (skyjet18/exteplayer3 v189):                           */
/* DTS/DTS-HD and TrueHD/MLP to AC-3 or E-AC-3 5.1, HE-AAC to AAC-LC.      */
/* ************************************************************************ */
#define AUDIO_XCODE_AC3 1
#define AUDIO_XCODE_AAC 2
#define AUDIO_XCODE_EAC3 4
#define AUDIO_XCODE_EAC3_BITRATE 768000
#define HAVE_AUDIO_XCODE (LIBAVCODEC_VERSION_MAJOR >= 58)
#define AUDIO_XCODE_MAX_DRIFT (200 * 90)
#define AUDIO_XCODE_PTS_WRAP (INT64_C(1) << 33)

static inline int64_t audio_xcode_pts_abs(int64_t value)
{
    return value < 0 ? -value : value;
}

static inline int64_t audio_xcode_pts_diff(int64_t a, int64_t b)
{
    return (int64_t)(((uint64_t)a - (uint64_t)b + AUDIO_XCODE_PTS_WRAP / 2) &
                     (AUDIO_XCODE_PTS_WRAP - 1)) - AUDIO_XCODE_PTS_WRAP / 2;
}

/* per codec: 0 off, 1 to AC-3, 2 to E-AC-3 */
static int32_t dts_ac3_transcode = 0;
static int32_t truehd_ac3_transcode = 0;
static int32_t aac_he_transcode = 0;

void aac_he_transcoder_set(const int32_t val)
{
    aac_he_transcode = val;
}

void dts_ac3_transcoder_set(const int32_t val)
{
    dts_ac3_transcode = val;
}

void truehd_ac3_transcoder_set(const int32_t val)
{
    truehd_ac3_transcode = val;
}

/* Bitmask of encoders available in the linked FFmpeg */
int32_t audio_transcode_caps(void)
{
#if HAVE_AUDIO_XCODE
    return (avcodec_find_encoder(AV_CODEC_ID_AC3) ? AUDIO_XCODE_AC3 : 0) |
           (avcodec_find_encoder(AV_CODEC_ID_AAC) ? AUDIO_XCODE_AAC : 0) |
           (avcodec_find_encoder(AV_CODEC_ID_EAC3) ? AUDIO_XCODE_EAC3 : 0);
#else
    return 0;
#endif
}

typedef struct
{
    AVCodecContext *encoder;
    SwrContext *swr;
    AVAudioFifo *fifo;
    AVPacket *packet;
    const void *stream;
    int target;
    int in_channels;
    int in_rate;
    int in_format;
    int out_channels;
    int failed;
    int64_t base_pts;
    int64_t sent;
    uint8_t *adts;
    unsigned int adts_size;
} AudioTranscoder_t;

static int AudioTranscoderIsHEAAC(AVStream *stream)
{
    const int profile = get_codecpar(stream)->profile;

#ifdef AV_PROFILE_AAC_HE
    if (profile == AV_PROFILE_AAC_HE || profile == AV_PROFILE_AAC_HE_V2 || profile == AV_PROFILE_MPEG2_AAC_HE)
#else
    if (profile == FF_PROFILE_AAC_HE || profile == FF_PROFILE_AAC_HE_V2 || profile == FF_PROFILE_MPEG2_AAC_HE)
#endif
        return 1;

    if (get_codecpar(stream)->codec_id == AV_CODEC_ID_AAC && get_codecpar(stream)->extradata_size >= 2)
    {
        MPEG4AudioConfig m4ac;
        memset(&m4ac, 0, sizeof(m4ac));
        if (avpriv_mpeg4audio_get_config(&m4ac, get_codecpar(stream)->extradata,
                                         get_codecpar(stream)->extradata_size * 8, 1) >= 0)
            return m4ac.sbr == 1 || m4ac.ps == 1;
    }
    return 0;
}

static int AudioTranscoderTarget(AVStream *stream, const char *encoding)
{
    enum AVCodecID id = get_codecpar(stream)->codec_id;
    int target = 0;
    int32_t dolby = 0;

    if (g_pcm_audio_export_enabled)
        return 0;

    if (id == AV_CODEC_ID_DTS)
        dolby = dts_ac3_transcode;
    else if (id == AV_CODEC_ID_TRUEHD || id == AV_CODEC_ID_MLP)
        dolby = truehd_ac3_transcode;

    if (dolby)
        target = (dolby == 2 && (audio_transcode_caps() & AUDIO_XCODE_EAC3)) ? AUDIO_XCODE_EAC3 : AUDIO_XCODE_AC3;
    else if (aac_he_transcode && (!strcmp(encoding, "A_AAC") || !strcmp(encoding, "A_AAC_LATM")) &&
             AudioTranscoderIsHEAAC(stream))
        target = AUDIO_XCODE_AAC;

    return target ? (target & audio_transcode_caps()) : 0;
}

static int AudioTranscoderSetupTrack(Track_t *track, uint32_t avIdx, AVStream *stream, const char *encoding, Track_t *reuseTrack)
{
    int target = AudioTranscoderTarget(stream, encoding);
    const AVCodec *codec;
    AVCodecContext *c;

    if (!target)
        return 0;

    if (reuseTrack && reuseTrack->Id == track->Id && reuseTrack->avCodecCtx)
    {
        track->avCodecCtx = reuseTrack->avCodecCtx;
        track->transcode = target;
        return 1;
    }

    codec = avcodec_find_decoder(get_codecpar(stream)->codec_id);
    c = codec ? wrapped_avcodec_get_context(avIdx, stream) : NULL;
    if (!c || (!avcodec_is_open(c) && avcodec_open2(c, codec, NULL) < 0))
    {
        ffmpeg_err("no decoder to transcode audio stream %d, it is played as it is\n", track->Id);
        return 0;
    }

    track->avCodecCtx = c;
    track->transcode = target;
    return 1;
}

#if HAVE_AUDIO_XCODE
static enum AVSampleFormat AudioTranscoderSampleFmt(const AVCodec *codec)
{
    const enum AVSampleFormat *fmt = NULL;
    const enum AVSampleFormat *it;
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(61, 13, 100)
    int count = 0;
    if (avcodec_get_supported_config(NULL, codec, AV_CODEC_CONFIG_SAMPLE_FORMAT, 0, (const void **)&fmt, &count) < 0)
        fmt = NULL;
#else
    fmt = codec->sample_fmts;
#endif
    if (!fmt || *fmt == AV_SAMPLE_FMT_NONE)
        return AV_SAMPLE_FMT_FLTP;
    for (it = fmt; *it != AV_SAMPLE_FMT_NONE; ++it)
    {
        if (*it == AV_SAMPLE_FMT_FLTP)
            return AV_SAMPLE_FMT_FLTP;
    }
    return *fmt;
}

static int AudioTranscoderFrameChannels(const AVFrame *frame)
{
#if HAVE_CH_LAYOUT
    return frame->ch_layout.nb_channels;
#else
    return frame->channels;
#endif
}

static uint64_t AudioTranscoderLayout(int target, int channels)
{
    static const uint64_t aac[] = { 0, AV_CH_LAYOUT_MONO, AV_CH_LAYOUT_STEREO, AV_CH_LAYOUT_SURROUND,
                                    AV_CH_LAYOUT_4POINT0, AV_CH_LAYOUT_5POINT0_BACK, AV_CH_LAYOUT_5POINT1_BACK };

    if (target == AUDIO_XCODE_AC3 || target == AUDIO_XCODE_EAC3)
        return AV_CH_LAYOUT_5POINT1;
    if (channels < 1)
        return 0;
    return aac[channels > 6 ? 6 : channels];
}

static void AudioTranscoderAdtsHeader(uint8_t *adts, int rate_index, int chan_config, int len)
{
    adts[0] = 0xFF;
    adts[1] = 0xF1;
    adts[2] = (1 << 6) | (rate_index << 2) | ((chan_config >> 2) & 1);
    adts[3] = ((chan_config & 3) << 6) | ((len >> 11) & 3);
    adts[4] = (len >> 3) & 0xFF;
    adts[5] = ((len & 7) << 5) | 0x1F;
    adts[6] = 0xFC;
}

static int64_t AudioTranscoderPts(int64_t base, int64_t samples, int rate)
{
    int64_t pts;

    if (base == (int64_t)INVALID_PTS_VALUE)
        return INVALID_PTS_VALUE;
    pts = base + av_rescale(samples, 90000, rate);
    return pts < 0 ? (int64_t)INVALID_PTS_VALUE : (pts & 0x01FFFFFFFFLL);
}

static int64_t AudioTranscoderBase(int64_t base, int64_t samples, int rate, int64_t frame_pts)
{
    int64_t ahead = av_rescale(samples, 90000, rate);

    if (frame_pts == (int64_t)INVALID_PTS_VALUE)
        return base;
    if (base != (int64_t)INVALID_PTS_VALUE &&
        audio_xcode_pts_abs(audio_xcode_pts_diff(frame_pts, base + ahead)) <= AUDIO_XCODE_MAX_DRIFT)
        return base;
    return frame_pts - ahead;
}

static void AudioTranscoderFree(AudioTranscoder_t *state)
{
    if (state->fifo)
        av_audio_fifo_free(state->fifo);
    state->fifo = NULL;
    swr_free(&state->swr);
    avcodec_free_context(&state->encoder);
    av_packet_free(&state->packet);
    av_freep(&state->adts);
    state->adts_size = 0;
}

static void AudioTranscoderClose(AudioTranscoder_t *state)
{
    AudioTranscoderFree(state);
    state->stream = NULL;
    state->target = 0;
    state->failed = 0;
}

static int AudioTranscoderInit(AudioTranscoder_t *state, const AVFrame *in)
{
    const int target = state->target;
    const AVCodec *codec = avcodec_find_encoder(target == AUDIO_XCODE_AC3 ? AV_CODEC_ID_AC3 :
                                                target == AUDIO_XCODE_EAC3 ? AV_CODEC_ID_EAC3 : AV_CODEC_ID_AAC);
    const uint64_t layout = AudioTranscoderLayout(target, state->in_channels);
    AVCodecContext *enc;
    int channels;
    int ret;

    if (!codec || !layout || in->sample_rate <= 0 ||
        (target == AUDIO_XCODE_AAC && avpriv_mpeg4audio_sample_rates[aac_get_sample_rate_index(in->sample_rate)] != in->sample_rate))
    {
        ffmpeg_err("no encoder for %d channels %d Hz\n", state->in_channels, in->sample_rate);
        return -1;
    }

    state->encoder = enc = avcodec_alloc_context3(codec);
    state->swr = swr_alloc();
    state->packet = av_packet_alloc();
    if (!enc || !state->swr || !state->packet)
        return -1;

#if HAVE_CH_LAYOUT
    av_channel_layout_from_mask(&enc->ch_layout, layout);
    channels = enc->ch_layout.nb_channels;
#else
    enc->channel_layout = layout;
    enc->channels = channels = av_get_channel_layout_nb_channels(layout);
#endif
    if (target == AUDIO_XCODE_AC3)
    {
        enc->bit_rate = 640000;
        enc->sample_rate = 48000;
    }
    else if (target == AUDIO_XCODE_EAC3)
    {
        enc->bit_rate = AUDIO_XCODE_EAC3_BITRATE;
        enc->sample_rate = 48000;
    }
    else
    {
        enc->bit_rate = 64000 * channels;
        enc->sample_rate = in->sample_rate;
#ifdef AV_PROFILE_AAC_LOW
        enc->profile = AV_PROFILE_AAC_LOW;
#else
        enc->profile = FF_PROFILE_AAC_LOW;
#endif
        enc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    }
    enc->sample_fmt = AudioTranscoderSampleFmt(codec);
    enc->time_base = (AVRational){1, enc->sample_rate};

    ret = avcodec_open2(enc, codec, NULL);
    if (ret < 0 || enc->frame_size <= 0)
    {
        ffmpeg_err("encoder init failed: %d\n", ret);
        return -1;
    }

#if HAVE_CH_LAYOUT
    {
        AVChannelLayout in_layout = {0};
        if (av_channel_layout_check(&in->ch_layout))
            av_channel_layout_copy(&in_layout, &in->ch_layout);
        else
            av_channel_layout_default(&in_layout, state->in_channels);
        av_opt_set_chlayout(state->swr, "in_chlayout", &in_layout, 0);
        av_opt_set_chlayout(state->swr, "out_chlayout", &enc->ch_layout, 0);
        av_channel_layout_uninit(&in_layout);
    }
#else
    av_opt_set_int(state->swr, "in_channel_layout",
                   in->channel_layout ? in->channel_layout : (uint64_t)av_get_default_channel_layout(state->in_channels), 0);
    av_opt_set_int(state->swr, "out_channel_layout", layout, 0);
#endif
    av_opt_set_sample_fmt(state->swr, "in_sample_fmt", in->format, 0);
    av_opt_set_sample_fmt(state->swr, "out_sample_fmt", enc->sample_fmt, 0);
    av_opt_set_int(state->swr, "in_sample_rate", in->sample_rate, 0);
    av_opt_set_int(state->swr, "out_sample_rate", enc->sample_rate, 0);
    av_opt_set_double(state->swr, "rematrix_maxval", 1.0, 0);

    ret = swr_init(state->swr);
    if (ret < 0)
    {
        ffmpeg_err("resampler init failed: %d\n", ret);
        return -1;
    }

    state->fifo = av_audio_fifo_alloc(enc->sample_fmt, channels, enc->frame_size * 2);
    if (!state->fifo)
        return -1;

    state->out_channels = channels;
    state->base_pts = INVALID_PTS_VALUE;
    state->sent = 0;
    ffmpeg_printf(1, "audio transcoder ready: %s %d channels %d Hz %d kbit/s\n",
                  codec->name, channels, enc->sample_rate, (int)(enc->bit_rate / 1000));
    return 0;
}

static void AudioTranscoderWrite(AudioTranscoder_t *state, Context_t *context, uint32_t packetStamp)
{
    AVPacket *packet = state->packet;
    AudioVideoOut_t out;
    int64_t pts = AudioTranscoderPts(state->base_pts,
                                     packet->pts != AV_NOPTS_VALUE ? packet->pts : state->sent - state->encoder->frame_size,
                                     state->encoder->sample_rate);

    memset(&out, 0, sizeof(out));
    out.data = packet->data;
    out.len = packet->size;
    out.pts = pts;
    out.type = "audio";
    if (state->target == AUDIO_XCODE_AAC)
    {
        const int len = packet->size + AAC_HEADER_LENGTH;

        av_fast_malloc(&state->adts, &state->adts_size, len);
        if (!state->adts || len > 0x1FFF)
            return;
        AudioTranscoderAdtsHeader(state->adts, aac_get_sample_rate_index(state->encoder->sample_rate),
                                  get_chan_config(state->out_channels), len);
        memcpy(state->adts + AAC_HEADER_LENGTH, packet->data, packet->size);
        out.data = state->adts;
        out.len = len;
    }
    if (pts != (int64_t)INVALID_PTS_VALUE)
        ls_set_pts(&ls_last_a, pts);
    if (!context->playback->BackWard && Write(context->output->audio->Write, context, &out, pts, packetStamp) < 0)
    {
        ffmpeg_err("(transcoded) writing data to audio device failed\n");
    }
}

static int AudioTranscoderEncode(AudioTranscoder_t *state, Context_t *context, uint32_t packetStamp)
{
    AVCodecContext *enc = state->encoder;
    int ret = 0;

    while (ret >= 0 && av_audio_fifo_size(state->fifo) >= enc->frame_size)
    {
        AVFrame *frame = wrapped_frame_alloc();
        if (!frame)
            return -1;

        frame->nb_samples = enc->frame_size;
        frame->format = enc->sample_fmt;
        frame->sample_rate = enc->sample_rate;
        frame->pts = state->sent;
#if HAVE_CH_LAYOUT
        ret = av_channel_layout_copy(&frame->ch_layout, &enc->ch_layout);
#else
        frame->channel_layout = enc->channel_layout;
        frame->channels = enc->channels;
#endif
        if (ret >= 0)
            ret = av_frame_get_buffer(frame, 0);
        if (ret >= 0 && av_audio_fifo_read(state->fifo, (void **)frame->extended_data, frame->nb_samples) < frame->nb_samples)
            ret = -1;
        if (ret >= 0)
            ret = avcodec_send_frame(enc, frame);
        wrapped_frame_free(&frame);
        if (ret < 0)
            break;

        state->sent += enc->frame_size;
        while ((ret = avcodec_receive_packet(enc, state->packet)) >= 0)
        {
            AudioTranscoderWrite(state, context, packetStamp);
            av_packet_unref(state->packet);
        }
        if (ret == AVERROR(EAGAIN))
            ret = 0;
    }
    return ret < 0 ? -1 : 0;
}

static int AudioTranscoderProcess(AudioTranscoder_t *state, Context_t *context, Track_t *track,
                                  AVFrame *decoded, int64_t frame_pts, int64_t packet_pts, uint32_t packetStamp)
{
    const int in_channels = AudioTranscoderFrameChannels(decoded);
    uint8_t **converted = NULL;
    int out_samples;
    int ret;

    if (state->stream != track->stream || state->target != track->transcode || in_channels != state->in_channels ||
        decoded->sample_rate != state->in_rate || decoded->format != state->in_format)
    {
        AudioTranscoderClose(state);
        state->stream = track->stream;
        state->target = track->transcode;
        state->in_channels = in_channels;
        state->in_rate = decoded->sample_rate;
        state->in_format = decoded->format;
        if (AudioTranscoderInit(state, decoded) < 0)
        {
            ffmpeg_err("audio transcoder set-up failed, no audio for this track\n");
            AudioTranscoderFree(state);
            state->failed = 1;
        }
    }
    if (state->failed)
        return -1;

    if (frame_pts == (int64_t)INVALID_PTS_VALUE && state->base_pts == (int64_t)INVALID_PTS_VALUE)
        frame_pts = packet_pts;
    state->base_pts = AudioTranscoderBase(state->base_pts, state->sent + av_audio_fifo_size(state->fifo),
                                          state->encoder->sample_rate, frame_pts);

    out_samples = av_rescale_rnd(swr_get_delay(state->swr, decoded->sample_rate) + decoded->nb_samples,
                                 state->encoder->sample_rate, decoded->sample_rate, AV_ROUND_UP);
    ret = av_samples_alloc_array_and_samples(&converted, NULL, state->out_channels, out_samples,
                                             state->encoder->sample_fmt, 0);
    if (ret >= 0)
    {
        ret = swr_convert(state->swr, converted, out_samples,
                          (const uint8_t **)decoded->extended_data, decoded->nb_samples);
        if (ret > 0 && av_audio_fifo_write(state->fifo, (void **)converted, ret) < ret)
            ret = -1;
        av_freep(&converted[0]);
        av_freep(&converted);
    }
    if (ret >= 0)
        ret = AudioTranscoderEncode(state, context, packetStamp);
    if (ret < 0)
    {
        ffmpeg_err("audio transcoding failed, no audio for this track\n");
        AudioTranscoderFree(state);
        state->failed = 1;
        return -1;
    }
    return 0;
}
#else
static void AudioTranscoderClose(AudioTranscoder_t *state)
{
    (void)state;
}

static int AudioTranscoderProcess(AudioTranscoder_t *state, Context_t *context, Track_t *track,
                                  AVFrame *decoded, int64_t frame_pts, int64_t packet_pts, uint32_t packetStamp)
{
    (void)state; (void)context; (void)track; (void)decoded; (void)frame_pts; (void)packet_pts; (void)packetStamp;
    return -1;
}
#endif

/* **************************** */
/* Worker Thread                */
/* **************************** */

static void FFMPEGThread(Context_t *context)
{
    char threadname[17];
    strncpy(threadname, __func__, sizeof(threadname));
    threadname[16] = 0;
    prctl (PR_SET_NAME, (unsigned long)&threadname);

    /* Definierter Start pro Session: knownGoodAVDelta/baselineAVDelta* sind
     * file-scope statics und damit ohne diesen Reset ueber mehrere
     * FFMPEGThread-Laeufe im selben Prozess hinweg sichtbar (z.B. bei
     * Playlist-/Mehrfachwiedergabe). Ein von einer vorherigen Datei
     * uebernommener Lock-Zustand haette mit dem neuen Stream nichts mehr zu
     * tun. */
    knownGoodAVDelta = 0;
    baselineAVDelta = 0;
    baselineAVDeltaLocked = 0;
    baselineStableCount = 0;

    AVPacket   packet;
    off_t   lastSeek = -1;
    int64_t lastPts = -1;
    int64_t currentVideoPts = -1;
    int64_t currentAudioPts = -1;
    
    /* lastVideoDts and lastAudioDts 
     * used in isTSLiveMode
     */
    int64_t lastVideoDts = -1;
    int64_t lastAudioDts = -1;

    /* Pointer-basierte PTS-Kontinuitaets-Korrektur an HLS-Splice-Grenzen, mit
     * Offset-Cache pro AVStream-Pointer statt einer einzelnen veraenderlichen
     * Offset-Variable (siehe resolveAndCachePtsOffset/lookupCachedPtsOffset):
     * springt der Demuxer waehrend eines Splices mehrfach zwischen zwei
     * Stream-Objekten hin und her, wird fuer jeden Pointer nur einmal
     * gelernt statt bei jedem Wechsel neu berechnet. */
    int64_t lastGoodVideoPts = -1;
    int64_t lastGoodAudioPts = -1;
    /* Siehe Kommentar an der PTS_EPOCH_MISMATCH_THRESHOLD-Abfrage in
     * resolveAndCachePtsOffset() - wird bei einem echten Seek auf true gesetzt
     * und von der jeweiligen Spur beim naechsten eigenen Relearn konsumiert. */
    bool videoJustSeeked = false;
    bool audioJustSeeked = false;
    /* Wird von der zuerst startenden Spur (Audio oder Video, je nachdem was
     * zuerst ein Paket liefert) einmalig auf deren allerersten rohen PTS
     * gesetzt und danach von BEIDEN Spuren beim eigenen ersten Lernen als
     * gemeinsamer Nullpunkt abgezogen (siehe resolveAndCachePtsOffset).
     * Ohne das behaelt eine Spur ohne fremde Laengenangabe (z.B. eine reine
     * Live-Webcam-URL) ihren vollen rohen, oft wallclock-artigen PTS-Wert als
     * Wiedergabeposition - fuer den Nutzer sichtbar als ein Player, der beim
     * Start nicht bei 0:00 sondern bei einem beliebigen, verwirrenden Wert
     * (z.B. "seit dem letzten Reset des Webcam-Encoders") losläuft, obwohl
     * die eigentliche Zeitanzeige inzwischen korrekt mitzaehlt (Laengen-
     * Overflow bereits separat gefixt). Der natuerliche A/V-Versatz bleibt
     * erhalten, da beide Spuren denselben Nullpunkt abziehen. */
    int64_t sessionBasePts = -1;
    /* Spiegelt PtsOffsetCacheEntry_t.trusted der jeweils zuletzt verwendeten
     * Cache-Zeile -- wird der Gegenspur beim naechsten Aufruf als
     * otherTrackTrusted mitgegeben (siehe resolveAndCachePtsOffset). */
    bool lastGoodVideoPtsTrusted = false;
    bool lastGoodAudioPtsTrusted = false;
    /* Paket-Zaehler-Zeitstempel des jeweils letzten gueltigen lastGoodPts-
     * Updates - Grundlage fuer die Cross-Track-Frische-Pruefung in
     * resolveAndCachePtsOffset() (siehe dort). */
    int64_t packetCounterAtLastGoodVideoPts = 0;
    int64_t packetCounterAtLastGoodAudioPts = 0;
    /* Wanduhr-Gegenstueck zu packetCounterAtLastGoodPts -- deckt den Fall ab,
     * dass waehrend eines langen Freezes BEIDE Spuren gleichzeitig kaum neue
     * Pakete bekommen und der Paketzaehler dadurch faelschlich "frisch"
     * anzeigt (siehe feedAVDeltaSample). 0 = noch nie gesetzt. */
    time_t lastGoodVideoPtsWallClock = 0;
    time_t lastGoodAudioPtsWallClock = 0;
    int64_t lastGoodVideoPtsMonoUs = 0;
    int64_t lastGoodAudioPtsMonoUs = 0;
    /* Waehrend PAUSE laeuft der Demuxer weiter (DVB-Puffer duerfen waehrend
     * PAUSE weiter gefuellt werden), bis die Ausgabepuffer voll sind, dann
     * blockiert der FFMPEGThread tief im Kernel beim blockierenden write()
     * auf das Hardware-Device (siehe Write() oben und linuxdvb_mipsel.c).
     * lastGoodVideoPtsMonoUs friert dadurch ein, und nach dem Fortsetzen
     * sieht das wie die Video-Gap-Luecke unten aus, obwohl der Decoder-
     * Puffer hier NICHT veraltet ist (der Decoder war ja ebenfalls
     * pausiert, keine stale Daten). Ein Polling auf isPaused am
     * Schleifenanfang greift dafuer nicht: der Thread haengt waehrend der
     * gesamten Pause im blockierenden write()-Syscall fest und kommt gar
     * nicht zurueck zum Schleifenanfang. Stattdessen wird hier der von
     * PlaybackContinue() (playback.c) synchron gesetzte Zeitstempel des
     * letzten PLAYBACK_CONTINUE verwendet: liegt der NACH dem letzten
     * bekannten guten Videopaket, erklaert eine Pause die Luecke, und der
     * Clear wird unterdrueckt. */
    extern int64_t g_lastPlaybackContinueMonoUs;
    PtsOffsetCacheEntry_t videoPtsOffsetCache[PTS_OFFSET_CACHE_SIZE];
    PtsOffsetCacheEntry_t audioPtsOffsetCache[PTS_OFFSET_CACHE_SIZE];
    memset(videoPtsOffsetCache, 0, sizeof(videoPtsOffsetCache));
    memset(audioPtsOffsetCache, 0, sizeof(audioPtsOffsetCache));
    int videoCacheNextSlot = 0;
    int audioCacheNextSlot = 0;

    int64_t totalPacketCounter = 0;

    int64_t multiContextLastPts[IPTV_AV_CONTEXT_MAX_NUM] = {INVALID_PTS_VALUE, INVALID_PTS_VALUE};

    AacPtsDejitter_t aacPtsDejitter;
    aac_pts_dejitter_reset(&aacPtsDejitter);

    int64_t showtime = 0;
    int64_t bofcount = 0;
    int32_t       err = 0;
    AudioVideoOut_t avOut;
    
    g_context = context;

    SwrContext *swr = NULL;
    AudioTranscoder_t audioTranscoder;
    memset(&audioTranscoder, 0, sizeof(audioTranscoder));
    AVFrame *decoded_frame = NULL;
    int32_t out_sample_rate = 44100;
#if HAVE_CH_LAYOUT
    AVChannelLayout out_channel_layout;
    av_channel_layout_default(&out_channel_layout, 2);
#else
    uint64_t out_channel_layout = AV_CH_LAYOUT_STEREO;
#endif
    int32_t out_channels = 2;
    uint32_t cAVIdx = 0;

    // for seek
    int64_t seek_target_seconds = 0;
    /* Unveraenderte Kopie von g_seek_target_seconds, bevor seek_target_seconds
     * weiter unten pro Kontext um start_time erhoeht wird - fuer den HTTP-
     * MPEG-TS-Byte-Seek, der die reine Zielzeit ab Stream-Anfang braucht.
     * Muss wie seek_target_seconds selbst innerhalb des Mutex uebernommen
     * werden, sonst koennte ein zwischenzeitlicher neuer Seek-Aufruf (z.B.
     * ein Flush-Seek bei Spurwechsel, der g_seek_target_seconds auf 0 setzt)
     * hier einen Wert liefern, der nicht mehr zu stamp/flush_only/is_zero_seek
     * dieser Iteration passt. */
    int64_t raw_seek_target_seconds = 0;
    bool do_seek_target_seconds = false;
    bool flush_only = false;
    bool is_zero_seek = false;
    bool seek_after = false;

    int64_t seek_target_bytes = 0;
    bool do_seek_target_bytes = false;
    int64_t prev_seek_time_sec = -1;
    void *stamp;

#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(56, 34, 100)
#ifdef __sh__
    Mpeg4P2Context *mpeg4p2_context = NULL;
#else
    Mpeg4P2Context *mpeg4p2_context = mpeg4p2_context_open();
#endif
#endif
#ifdef HAVE_FLV2MPEG4_CONVERTER
    Flv2Mpeg4Context flv2mpeg4_context;
    memset(&flv2mpeg4_context, 0, sizeof(Flv2Mpeg4Context));
#endif
    ffmpeg_printf(10, "\n");
    while ( context->playback->isCreationPhase )
    {
        ffmpeg_printf(10, "Thread waiting for end of init phase...\n");
        usleep(1000);
    }
    ffmpeg_printf(10, "Running!\n");

    uint32_t bufferSize = 0;
    context->output->Command(context, OUTPUT_GET_BUFFER_SIZE, &bufferSize);
    ffmpeg_printf(10, "bufferSize [%u]\n", bufferSize);

    int awaitAudio = g_hls_await_audio;
#ifdef HAVE_KEYFRAME_TRICK
    trickUnwindable = false;
    trickHold = false;
    trickSpeed = 0;
    trickStep = false;
    trickSought = false;
    seekWaitVideoKey = false;
    readKeyCount = 0;
    readKeyNext = 0;
#endif
    fake_range_reset(&fakeRange);
    int startAudio = 0;

    int8_t isWaitingForFinish = 0;
    while ( context && context->playback && context->playback->isPlaying )
    {
        /* Spaet einsetzender HLS-Ton (skyjet18 2736be2): ganz oben, VOR
         * getMutex(), weil container_ffmpeg_update_tracks() selbst
         * getMutex_wr() nimmt - getMutex()/getMutex_wr() ist ein
         * pthread_rwlock_t, ein wrlock() aus demselben Thread waehrend der
         * eigene rdlock() schon haelt waere ein echter Deadlock. */
        if (startAudio)
        {
            startAudio = 0;
            awaitAudio = 0;
            g_hls_await_audio = 0;
            container_ffmpeg_update_tracks(context, context->playback->uri, 0);
            if (context->playback->isAudio && context->output && context->output->audio)
            {
                /* Leere Listen werden in HandleTracks() (main/exteplayer.c)
                 * nicht mehr gecacht, daher kein konkurrierender Eingriff auf
                 * tracks_cache aus dem Play-Thread noetig. */
                if (context->output->audio->Command(context, OUTPUT_OPEN, "audio") == 0)
                {
                    context->output->Command(context, OUTPUT_AVSYNC, NULL);
                    context->output->audio->Command(context, OUTPUT_PLAY, "audio");
                    E2iSendMsg("{\"a_added\":{}}\n");
                }
            }
        }

        /* When user press PAUSE we call pause on AUDIO and VIDEO decoders,
         * we will not wait here because we can still fill
         * DVB drivers buffers at PAUSE time
         *
         */
#ifdef __sh__
        /* ST DVB drivers skip data if they are written during pause 
         * so, we must wait here if there is not buffering queue
         */
        if (0 == bufferSize && context->playback->isPaused) 
        {
            ffmpeg_printf(20, "paused\n");
            reset_finish_timeout();
            usleep(10000);
            continue;
        }
#endif

        if (context->playback->isSeeking) 
        {
            ffmpeg_printf(10, "seeking\n");
            reset_finish_timeout();
            usleep(10000);
            continue;
        }

#ifdef HAVE_KEYFRAME_TRICK
        /* the read lock is taken again at once while packets are dropped:
         * a trick command waiting for the write lock gets it now */
        if (__atomic_load_n(&trickCmdWaiting, __ATOMIC_SEQ_CST))
            usleep(2000);
#endif
        getMutex(__FILE__, __FUNCTION__,__LINE__);

        if (!context->playback || !context->playback->isPlaying || context->playback->isSeeking)
        {
            releaseMutex(__FILE__, __FUNCTION__,__LINE__);
            if(!isWaitingForFinish)
            {
                reset_finish_timeout();
            }
            continue;
        }

        /* Stempel des Pakets, das in diesem Durchlauf gelesen wird (skyjet18
         * 5462818): PlaybackSeek()/PlaybackStop()/container_ffmpeg_switch_
         * audio() laufen aus einem ANDEREN Thread, ohne getMutex() zu nehmen
         * - erhoehen sie den Stempel waehrend wir unten noch am selben Paket
         * arbeiten, erkennt Write() das per Vergleich mit dem dann aktuellen
         * Wert und verwirft das Paket, statt es noch auf die alte Position
         * zu schreiben. */
        uint32_t packetStamp = PlaybackStampGet(context);

        getSeekMutex();
        if (g_do_seek_target_seconds) 
        {
            do_seek_target_seconds = g_do_seek_target_seconds;
            seek_target_seconds = g_seek_target_seconds;
            raw_seek_target_seconds = g_seek_target_seconds;
            stamp = g_stamp;
            packetStamp = (uint32_t)(uintptr_t)stamp;
            flush_only = g_seek_flush_only;
            g_seek_flush_only = false;
            is_zero_seek = g_is_zero_seek;
            g_is_zero_seek = false;
            seek_after = g_seek_after;
            g_seek_after = false;
            g_do_seek_target_seconds = false;
#ifdef HAVE_KEYFRAME_TRICK
            trickHold = false;
#endif
        }
        releaseSeekMutex();

        if (do_seek_target_seconds || do_seek_target_bytes) 
        {
            isWaitingForFinish = 0;
            if (do_seek_target_seconds)
            {
                ffmpeg_printf(10, "seek_target_seconds[%"PRId64"]\n", seek_target_seconds);
                uint32_t i = 0;
                for(; !flush_only && i<IPTV_AV_CONTEXT_MAX_NUM; i+=1)
                {
                    multiContextLastPts[i] = INVALID_PTS_VALUE;
                    if(NULL != avContextTab[i])
                    {
                        if (i == 1)
                        {
                            prev_seek_time_sec = seek_target_seconds;
                        }
                        if (i == 0)
                        {
                            fake_range_seek(&fakeRange, raw_seek_target_seconds,
                                            !is_zero_seek && !use_custom_io[0] && fake_range_input(avContextTab[0]));
                        }
                        if (avContextTab[i]->start_time != AV_NOPTS_VALUE)
                        {
                            seek_target_seconds += avContextTab[i]->start_time;
                        }
                        /* Ein Seek kann den Stream von einem bereits erreichten EOF
                         * wegbewegen (z.B. zurueckspringen nach Vorspulen ans Ende) -
                         * ohne diesen Reset wuerde der naechste, an sich harmlose
                         * Lesefehler an der neuen Position faelschlich sofortiges
                         * Schliessen statt der Netzwerk-Gnadenfrist ausloesen. */
                        isEOFReached[i] = 0;

                        int seek_done = 0;
                        /* Schneller Byte-Seek fuer HTTP-MPEG-TS-Streams (z.B. ueber ein
                         * Drittanbieter-Plugin wiedergegebene Timeshift-URLs, Typ 4097):
                         * MPEG-TS hat keine Index-Tabelle, ein Zeitstempel-Seek zwingt FFmpeg (seek.c) in
                         * ff_seek_frame_binary() - eine binaere Intervallsuche mit bis zu
                         * 25 Einzelschritten. Jeder Schritt schliesst/oeffnet bei HTTP eine
                         * komplett neue TCP-Verbindung (http.c: http_seek_internal()), macht
                         * 30-40s Verzoegerung bei normaler Internet-Latenz. GStreamer ("original")
                         * umgeht das bei MPEG-TS/HTTP mit einer linearen Byte-Schaetzung und
                         * genau einem HTTP-Range-Request - das wird hier nachgebildet mit
                         * AVSEEK_FLAG_BYTE, sofern Dateigroesse und Gesamtdauer bekannt sind.
                         * Kompromiss: bei stark schwankender Bitrate (VBR) kann der Sprung ein
                         * paar Sekunden neben dem exakten Ziel landen statt frame-genau zu sein -
                         * derselbe akzeptierte Kompromiss wie bei GStreamer.
                         * is_zero_seek (interner 0-Sekunden-Flush beim Ton-/Untertitelspur-
                         * wechsel, siehe g_is_zero_seek) wird bewusst ausgenommen: ohne diese
                         * Ausnahme wuerde ein reiner Spurwechsel bei VBR-Streams durch die
                         * Byte-Schaetzung einen kleinen, ungewollten Zeitsprung verursachen. */
                        if (!is_zero_seek && !seek_after && avContextTab[i]->pb && avContextTab[i]->iformat &&
                            0 == strncmp(avContextTab[i]->iformat->name, "mpegts", 6) &&
                            avContextTab[i]->url &&
                            (0 == strncmp(avContextTab[i]->url, "http://", 7) || 0 == strncmp(avContextTab[i]->url, "https://", 8)))
                        {
                            int64_t file_size = avio_size(avContextTab[i]->pb);
                            int64_t total_duration = avContextTab[i]->duration;
                            if (total_duration <= 0)
                            {
                                Track_t *trk = NULL;
                                if (context->manager->video && context->manager->video->Command(context, MANAGER_GET_TRACK, &trk) >= 0 && trk && trk->duration > 0)
                                    total_duration = trk->duration * 1000;
                                else if (context->manager->audio && context->manager->audio->Command(context, MANAGER_GET_TRACK, &trk) >= 0 && trk && trk->duration > 0)
                                    total_duration = trk->duration * 1000;
                            }

                            /* Dynamische Dauer-Schaetzung ueber bisher gelesene Bytes und PTS,
                             * falls der Stream-Header keine Gesamtdauer enthaelt: */
                            if (file_size > 0 && total_duration <= 0)
                            {
                                int64_t cur_bytes = avio_tell(avContextTab[i]->pb);
                                if (cur_bytes > 0 && latestPts > 0)
                                {
                                    int64_t elapsed_us = av_rescale(latestPts, AV_TIME_BASE, 90000);
                                    if (elapsed_us > 0)
                                    {
                                        total_duration = av_rescale(file_size, elapsed_us, cur_bytes);
                                    }
                                }
                            }

                            if (file_size > 0 && total_duration > 0)
                            {
                                /* WICHTIG: Fuer den Byte-Seek muss raw_seek_target_seconds (relative
                                 * Zeit ab Stream-Anfang, unveraendert seit der Mutex-geschuetzten
                                 * Uebernahme oben) genutzt werden, NICHT die globale
                                 * g_seek_target_seconds direkt: seek_target_seconds enthaelt ab hier
                                 * avContextTab[i]->start_time (Sende-PTS von zig Stunden), was bei
                                 * Division durch total_duration die Dateigroesse um ein Vielfaches
                                 * uebersteigen und sofort ans Dateiende (EOF) springen wuerde. Ein
                                 * direkter Zugriff auf die globale Variable waere ausserdem
                                 * ungeschuetzt (einzige Stelle in dieser Datei ohne
                                 * getSeekMutex()/releaseSeekMutex()) und koennte durch einen
                                 * zwischenzeitlich eintreffenden neuen Seek-Aufruf (z.B. einen
                                 * Flush-Seek bei Spurwechsel, der g_seek_target_seconds auf 0
                                 * setzt) einen Wert liefern, der nicht mehr zu stamp/flush_only/
                                 * is_zero_seek dieser Iteration passt. */
                                int64_t target_byte = av_rescale(raw_seek_target_seconds, file_size, total_duration);
                                target_byte = (target_byte / 188) * 188;
                                if (target_byte < 0)
                                    target_byte = 0;
                                if (target_byte >= file_size)
                                    target_byte = (file_size > 188) ? (file_size - 188) : 0;

                                ffmpeg_printf(10, "HTTP MPEG-TS fast byte seek: target_byte[%"PRId64"] file_size[%"PRId64"] duration[%"PRId64"]\n",
                                              target_byte, file_size, total_duration);

                                if (avformat_seek_file(avContextTab[i], -1, INT64_MIN, target_byte, INT64_MAX, AVSEEK_FLAG_BYTE) >= 0)
                                {
                                    seek_done = 1;
                                }
                            }
                        }

                        if (!seek_done)
                        {
                            int seeked = -1;
                            if (seek_after)
                            {
                                seeked = avformat_seek_file(avContextTab[i], -1, seek_target_seconds, seek_target_seconds, INT64_MAX, 0);
                                if (seeked < 0)
                                    ffmpeg_printf(10, "no keyframe after %"PRId64" us in context %u\n", seek_target_seconds, i);
                            }
                            if (seeked < 0)
                                avformat_seek_file(avContextTab[i], -1, INT64_MIN, seek_target_seconds, INT64_MAX, 0);
                        }
                    }
                    else
                    {
                        break;
                    }
                }
                /* resolveAndCachePtsOffset() wurde fuer Live-Stream-Diskontinuitaeten
                 * (z.B. Werbe-Splices) gebaut und kann einen legitimen Seek nicht von
                 * einer ungewollten Diskontinuitaet unterscheiden - ein PTS-Sprung ueber
                 * PTS_JUMP_RELEARN_THRESHOLD loest "relearn" aus, das den Offset genau so
                 * waehlt, dass corrected == lastGoodPts bleibt (siehe dort), der Sprung
                 * wird also aktiv herausgerechnet und die Wiedergabe "kriecht" scheinbar
                 * an der alten Position weiter, obwohl der Demuxer bereits korrekt an der
                 * neuen Position liest. Reset erzwingt den "noch nie gelernt"-Zweig
                 * (offset = sessionBasePts statt Fortsetzung von lastGoodPts);
                 * sessionBasePts bleibt bewusst unangetastet (Datei-Start-Nullpunkt,
                 * nicht seek-abhaengig). Betrifft nur diesen Seek-Codepfad, die
                 * Werbesprung-Erkennung bei Live-Streams laeuft ueber denselben
                 * Mechanismus ausserhalb eines Seek-Befehls und bleibt unberuehrt. */
                if (!flush_only)
                {
                    lastGoodVideoPts = -1;
                    lastGoodAudioPts = -1;
                    memset(videoPtsOffsetCache, 0, sizeof(videoPtsOffsetCache));
                    memset(audioPtsOffsetCache, 0, sizeof(audioPtsOffsetCache));
                    videoJustSeeked = true;
                    audioJustSeeked = true;
                }
                flush_only = false;
                reset_finish_timeout();
                /*
                if (bufferSize > 0)
                {
                    context->output->Command(context, OUTPUT_CLEAR, NULL);
                }
                */
            } 
            else
            {
                fake_range_reset(&fakeRange);
                container_ffmpeg_seek_bytes(seek_target_bytes);
            }
            do_seek_target_seconds = false;
            do_seek_target_bytes = false;
            seek_after = false;
            
            restart_audio_resampling = 1;
            currentVideoPts = -1;
            currentAudioPts = -1;
            latestPts = 0;
            latest_pts_publish();
            aac_pts_dejitter_reset(&aacPtsDejitter);
#ifdef HAVE_KEYFRAME_TRICK
            /* a trick step may have been waiting */
            seekWaitVideoKey = false;
            seekVideoKeyPts = INVALID_PTS_VALUE;
            seekVideoSkipped = 0;
#endif

            // flush streams
            uint32_t i = 0;
            for(i=0; i<IPTV_AV_CONTEXT_MAX_NUM; i+=1)
            {
                if(NULL != avContextTab[i])
                {
                    if (i != 1)
                    {
                        wrapped_avcodec_flush_buffers(i);
                    }
                }
                else
                {
                    break;
                }
            }
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(56, 34, 100)
            mpeg4p2_context_reset(mpeg4p2_context);
#endif
#ifdef HAVE_FLV2MPEG4_CONVERTER
            flv2mpeg4_context_reset(&flv2mpeg4_context);
#endif
        }

#ifdef HAVE_KEYFRAME_TRICK
        if (trickHold)
        {
            /* a front end that does not seek after the end: on after 2 s */
            if (av_gettime_relative() < trickHoldUs)
            {
                releaseMutex(__FILE__, __FUNCTION__,__LINE__);
                usleep(5000);
                continue;
            }
            trickHold = false;
        }
        if (trickSpeed && trickStep && avContextTab[0])
        {
            fake_range_reset(&fakeRange);
            if (av_gettime_relative() < trickDueUs)
            {
                releaseMutex(__FILE__, __FUNCTION__,__LINE__);
                usleep(5000);
                continue;
            }
            int64_t key = av_rescale(trickKeyPts, AV_TIME_BASE, 90000);
            int64_t step90 = (int64_t)trickSpeed * TRICK_STEP_90K * (1LL << trickMiss);
            int64_t target = key + av_rescale(step90, AV_TIME_BASE, 90000);
            trickReadOnPts = trickSpeed > 0 ? trickKeyPts + step90 / 2 : INVALID_PTS_VALUE;
            trickCheckUs = AV_NOPTS_VALUE;
            trickCheckKeyUs = key;
            trickCheckStepUs = target - key;
            if (avContextTab[0]->start_time != AV_NOPTS_VALUE)
            {
                key += avContextTab[0]->start_time;
                target += avContextTab[0]->start_time;
            }
            AVFormatContext *in = avContextTab[0];
            int bytesOk = trick_bytes_ok(in);
            int ret = -1;
            if (!trickUseBytes || !bytesOk)
            {
                ret = trickSpeed > 0 ?
                    avformat_seek_file(in, -1, key + 1, target, INT64_MAX, 0) :
                    avformat_seek_file(in, -1, INT64_MIN, target, key - 1, 0);
                ffmpeg_printf(10, "trick: seek from %"PRId64" to %"PRId64" us: %d\n", key, target, ret);
                if (ret >= 0 && trickHttp)
                    trickCheckUs = trickCheckKeyUs + trickCheckStepUs;
            }
            if (ret < 0 && bytesOk)
            {
                int64_t size = avio_size(in->pb);
                int64_t rate = in->bit_rate > 0 ? in->bit_rate / 8 :
                               (size > 0 && in->duration > 0 ? av_rescale(size, AV_TIME_BASE, in->duration) : 0);
                if (rate > 0)
                {
                    int64_t from = trickKeyPos >= 0 ? trickKeyPos : av_rescale(trickKeyPts, rate, 90000);
                    int64_t pos = from + av_rescale(step90, rate, 90000);
                    if (pos < 0 && from > 0)
                        pos = 0;
                    ret = -1;
                    if (pos >= 0 && (size <= 0 || pos < size))
                    {
                        ret = avformat_seek_file(in, -1, INT64_MIN, pos, INT64_MAX, AVSEEK_FLAG_BYTE);
                        ffmpeg_printf(10, "trick: seek from byte %"PRId64" to %"PRId64": %d\n", from, pos, ret);
                    }
                    if (ret >= 0 && trickHttp && trickKeyPos >= 0 && trickKeyPosPts != INVALID_PTS_VALUE)
                    {
                        trickCheckKeyUs = av_rescale(trickKeyPosPts, AV_TIME_BASE, 90000);
                        trickCheckUs = trickCheckKeyUs + trickCheckStepUs;
                    }
                }
            }
            if (ret < 0)
            {
                /* the end or the start: the last picture stays */
                ffmpeg_printf(10, "trick: seek to %"PRId64" us failed (%d)\n", target, ret);
                trickDueUs = INT64_MAX;
                E2iSendMsg("{\"PLAYBACK_TRICK_END\":{\"dir\":%d}}\n", trickSpeed > 0 ? 1 : -1);
                releaseMutex(__FILE__, __FUNCTION__,__LINE__);
                continue;
            }
            /* War der Demuxer bei einer kurzen Datei oder am Filmende bereits
             * im EOF-Wartezustand (isWaitingForFinish == 1), muss das nach dem
             * Trick-Seek zurueckgesetzt werden, sonst ueberspringt die Schleife
             * av_read_frame() und beendet den Player per Finish-Timeout mitten
             * beim Spulen. */
            isWaitingForFinish = 0;
            isEOFReached[0] = 0;
            reset_finish_timeout();
            /* PTS-Offset-Cache wie nach einem regulären Seek zurücksetzen
             * (sessionBasePts bleibt erhalten), damit resolveAndCachePtsOffset()
             * den Spulsprung nicht als Diskontinuität herausrechnet. */
            lastGoodVideoPts = -1;
            lastGoodAudioPts = -1;
            memset(videoPtsOffsetCache, 0, sizeof(videoPtsOffsetCache));
            memset(audioPtsOffsetCache, 0, sizeof(audioPtsOffsetCache));
            videoJustSeeked = true;
            audioJustSeeked = true;
            lastVideoDts = -1;
            lastAudioDts = -1;
            trickStep = false;
            trickSought = true;
            seekWaitVideoKey = true;
            seekVideoKeyPts = INVALID_PTS_VALUE;
            seekVideoSkipped = 0;
        }
#endif

        int ffmpegStatus = 0;
        if(!isWaitingForFinish)
        {
            if(NULL != avContextTab[1])
            {
                if (prev_seek_time_sec >= 0)
                {
                    if (multiContextLastPts[0] != INVALID_PTS_VALUE) {
                        int64_t target = av_rescale(multiContextLastPts[0], AV_TIME_BASE, 90000);
                        avformat_seek_file(avContextTab[1], -1, INT64_MIN, target, INT64_MAX, 0);
                        prev_seek_time_sec = -1;
                        wrapped_avcodec_flush_buffers(1);
                        cAVIdx = 1;
                    } else {
                        cAVIdx = 0;
                    }
                } else {
                    if (multiContextLastPts[0] != INVALID_PTS_VALUE && multiContextLastPts[1] != INVALID_PTS_VALUE) {
                        cAVIdx = multiContextLastPts[0] < multiContextLastPts[1] ? 0 : 1;
                    } else {
                        cAVIdx = !cAVIdx;
                    }
                }
            }
            else
            {
                cAVIdx = 0;
            }
#ifdef HAVE_KEYFRAME_TRICK
            /* the keyframes come from the video context */
            if (trickSpeed)
            {
                cAVIdx = 0;
            }
#endif
        }

        if (bufferSize > 0)
        {
            LinuxDvbBuffSetStamp(stamp);
        }

        if( !isWaitingForFinish )
        {
            ffmpegStatus = av_read_frame(avContextTab[cAVIdx], &packet);
        }

        if (!isWaitingForFinish && (ffmpegStatus == 0) )
        {
            int64_t pts = 0;
            int64_t dts = 0;
            Track_t *videoTrack = NULL;
            Track_t *audioTrack = NULL;
            Track_t *subtitleTrack = NULL;

            int32_t pid = avContextTab[cAVIdx]->streams[packet.stream_index]->id;
            /* Der Stream des AKTUELLEN Pakets, direkt aus dem Demuxer. Bewusst
             * nicht videoTrack->stream/audioTrack->stream verwenden: die werden
             * nur aufgefrischt, wenn sich die (bei HLS pro Variante konstante,
             * nicht pro Segment eindeutige) Id aendert - bleibt sie bei einem
             * Ad-Splice zufaellig gleich, zeigen Track->stream weiter auf ein
             * altes, gueltiges aber falsches AVStream-Objekt mit abweichender
             * time_base (beobachtet 2026-07-26: Werbespot-zu-Werbespot-
             * Uebergaenge liefen deswegen minutenlang in einer PTS-Schleife). */
            AVStream *pktStream = avContextTab[cAVIdx]->streams[packet.stream_index];

            /* Spaet einsetzender HLS-Ton (skyjet18 2736be2): erstes echtes
             * Audiopaket seit dem Open markiert hier nur den Trigger, der
             * eigentliche Output-Open/Play-Aufbau passiert oben am
             * Schleifenanfang vor getMutex() (siehe startAudio). */
            if (awaitAudio && get_codecpar(pktStream)->codec_type == AVMEDIA_TYPE_AUDIO)
            {
                awaitAudio = 0;
                startAudio = 1;
            }

            /* Nur fuer DASH: bei HLS haelt eigener Code in
             * container_ffmpeg_update_tracks() eine noch nicht klassifizierte
             * "user private" PID absichtlich dauerhaft offen (SSAI-Werbe-
             * Segment-Marker, siehe Kommentar dort) - unprobed_stream_ended()
             * wuerde genau die nach dem ersten Paket wieder verwerfen und
             * damit die eigene SSAI-Werbeuebergangs-Logik aushebeln (live
             * reproduziert: Bild/Ton direkt nach dem ersten Werbeblock
             * asynchron). */
            if (!isWaitingForFinish && avContextTab[cAVIdx]->iformat &&
                !strcmp(avContextTab[cAVIdx]->iformat->name, "dash") &&
                unprobed_stream_ended(pktStream))
            {
                /* Stream war fuers Probing offen, FFmpeg hat trotzdem keinen
                 * Codec gefunden - ab jetzt verwerfen, siehe
                 * unprobed_stream_ended() oben. */
                wrapped_packet_unref(&packet);
                releaseMutex(__FILE__, __FUNCTION__,__LINE__);
                continue;
            }

            /* Diagnose (siehe g_videoPacketsSeenFromDemuxer oben): direkt am
             * AVPacket-Typ gemessen, bevor irgendeine Id-/Routing-Entscheidung
             * greift -- zaehlt also auch Videopakete, die der spaetere
             * Id-Abgleich faelschlich verwirft. */
            if (g_verbose_logging && get_codecpar(pktStream)->codec_type == AVMEDIA_TYPE_VIDEO)
            {
                g_videoPacketsSeenFromDemuxer++;
            }
            if (g_verbose_logging)
            {
                int64_t nowUsForPipelineLog = av_gettime_relative();
                if ((nowUsForPipelineLog - g_lastVideoPipelineLogMonoUs) > 1000000LL)
                {
                    g_lastVideoPipelineLogMonoUs = nowUsForPipelineLog;
                    FILE *vplog = fopen("/tmp/exteplayer3_video_pipeline.log", "a");
                    if (vplog)
                    {
                        fprintf(vplog, "%ld VIDEO_PIPELINE seenFromDemuxer=%lld discardedDup=%lld written=%lld bytesWritten=%lld\n",
                                (long)time(NULL),
                                (long long)g_videoPacketsSeenFromDemuxer,
                                (long long)g_videoPacketsDiscardedDup,
                                (long long)g_videoPacketsWritten,
                                (long long)g_videoBytesWritten);
                        fclose(vplog);
                    }
                }
            }

            multiContextLastPts[cAVIdx] = calcPts(pktStream, packet.pts);
            ffmpeg_printf(200, "Ctx %d PTS: %"PRId64" PTS[1] %"PRId64"\n", cAVIdx, multiContextLastPts[cAVIdx], multiContextLastPts[1]);

            /* Zaehlt JEDES von av_read_frame() erfolgreich gelieferte Paket,
             * unabhaengig von Typ/Routing/Discard -- Grundlage fuer die
             * paketzaehlerbasierte Cross-Track-Frische-Pruefung in
             * resolveAndCachePtsOffset() (siehe OTHER_TRACK_FRESHNESS_LIMIT). */
            totalPacketCounter++;
            /* Nur alle 30 Pakete pruefen: fuer Songtitel-Aktualisierungen mehr
             * als ausreichend haeufig, vermeidet aber unnoetige av_opt_get()-
             * Aufrufe bei hochbitratigen Video-Streams ohne jede ICY-Metadaten
             * (dort faende sich sonst bei jedem einzelnen Paket nichts). */
            if ((totalPacketCounter % 30) == 0)
                checkStreamMetadataUpdate(avContextTab[cAVIdx]);

            reset_finish_timeout();
            if(avContextTab[cAVIdx]->streams[packet.stream_index]->discard != AVDISCARD_ALL)
            {
                if (context->manager->video->Command(context, MANAGER_GET_TRACK, &videoTrack) < 0)
                {
                    ffmpeg_err("error getting video track\n");
                }
                
                if (context->manager->audio->Command(context, MANAGER_GET_TRACK, &audioTrack) < 0)
                {
                    ffmpeg_err("error getting audio track\n");
                }
                
                if (context->manager->subtitle->Command(context, MANAGER_GET_TRACK, &subtitleTrack) < 0)
                {
                    ffmpeg_err("error getting subtitle track\n");
                }
            }
            else
            {
                ffmpeg_printf(1, "SKIP DISCARDED PACKET packed_size[%d] stream_index[%d] pid[%d]\n", packet.size, (int)packet.stream_index, pid);
            }

            /* Legt der HLS-/MPEGTS-Demuxer bei einem Segment- oder PMT-Uebergang
             * (z.B. Ad-Splice) ein neues AVStream-Objekt fuer dieselbe logische
             * Spur an, bekommt es eine neue eigene ->id. videoTrack->Id/
             * audioTrack->Id werden aber nur einmal beim initialen Track-Setup
             * gesetzt. Ohne Auffrischung schlaegt der Identitaetsabgleich
             * (Id == pid) ab diesem Punkt dauerhaft fehl -- Pakete kommen zwar
             * weiter an, werden aber nie mehr an den Decoder geschrieben (Bild/
             * Ton bleiben aus). Bei Typ-Uebereinstimmung aber Id-Mismatch daher
             * den Track auf den neuen Stream ummelden. */
            {
                if (videoTrack && videoTrack->AVIdx == cAVIdx && videoTrack->Id != pid &&
                    get_codecpar(pktStream)->codec_type == AVMEDIA_TYPE_VIDEO &&
                    !(pktStream->disposition & AV_DISPOSITION_ATTACHED_PIC))
                {
                    bool haveValidDims = get_codecpar(pktStream)->width > 0 && get_codecpar(pktStream)->height > 0;

                    /* Frueher wurde die Id-/Stream-Ummeldung erst nach bis zu 20
                     * Paketen (oder sobald gueltige Dimensionen da waren) committet.
                     * In der Zwischenzeit passte weder Video- noch Audio-Id zum
                     * Paket, es wurde unbeobachtet verworfen - nachweislich echte
                     * Videopakete (siehe DROPPED-Log), was zu sichtbaren
                     * Standbildern fuehren kann. Jetzt: Id/Stream sofort umschalten
                     * (wie beim Audio-Pfad), Dimensionen aber erst uebernehmen,
                     * sobald sie tatsaechlich verfuegbar sind - bis dahin gelten die
                     * alten Werte als beste Vermutung weiter, aber es wird kein
                     * einziges Paket mehr verworfen. */
                    videoTrack->Id = pid;
                    videoTrack->stream = (void*)pktStream;
                    pktStream->discard = AVDISCARD_DEFAULT; /* sicherstellen, dass der neue Stream nicht als "nicht benoetigt" gilt */
                    if (haveValidDims)
                    {
                        videoTrack->width = get_codecpar(pktStream)->width;
                        videoTrack->height = get_codecpar(pktStream)->height;
                        videoTrack->aspect_ratio_num = pktStream->sample_aspect_ratio.num;
                        videoTrack->aspect_ratio_den = pktStream->sample_aspect_ratio.den;
                        if (0 == videoTrack->aspect_ratio_num || 0 == videoTrack->aspect_ratio_den)
                        {
                            videoTrack->aspect_ratio_num = get_codecpar(pktStream)->sample_aspect_ratio.num;
                            videoTrack->aspect_ratio_den = get_codecpar(pktStream)->sample_aspect_ratio.den;
                        }
                        {
                            AVRational rateRational = get_frame_rate(pktStream);
                            if (rateRational.den != 0)
                            {
                                videoTrack->frame_rate = (uint32_t)(1000 * (int64_t)(rateRational.num) / (int64_t)(rateRational.den));
                            }
                        }
                        videoTrack->TimeScale = (videoTrack->frame_rate < 23970) ? 1001 : 1000;
                    }
                    /* sonst: alte width/height/frame_rate/TimeScale/extraData behalten (beste Vermutung) */
                    if (get_codecpar(pktStream)->extradata_size > 0)
                    {
                        videoTrack->extraData = get_codecpar(pktStream)->extradata;
                        videoTrack->extraSize = get_codecpar(pktStream)->extradata_size;
                    }
                }
                else if (videoTrack && videoTrack->AVIdx == cAVIdx && videoTrack->Id == pid &&
                         get_codecpar(pktStream)->codec_type == AVMEDIA_TYPE_VIDEO &&
                         (0 == videoTrack->width || 0 == videoTrack->height) &&
                         get_codecpar(pktStream)->width > 0 && get_codecpar(pktStream)->height > 0)
                {
                    /* Dimensionen kamen erst ein paar Pakete NACH der sofortigen
                     * Id-Umschaltung an - jetzt nachtragen. */
                    videoTrack->width = get_codecpar(pktStream)->width;
                    videoTrack->height = get_codecpar(pktStream)->height;
                    videoTrack->aspect_ratio_num = pktStream->sample_aspect_ratio.num;
                    videoTrack->aspect_ratio_den = pktStream->sample_aspect_ratio.den;
                    if (0 == videoTrack->aspect_ratio_num || 0 == videoTrack->aspect_ratio_den)
                    {
                        videoTrack->aspect_ratio_num = get_codecpar(pktStream)->sample_aspect_ratio.num;
                        videoTrack->aspect_ratio_den = get_codecpar(pktStream)->sample_aspect_ratio.den;
                    }
                    {
                        AVRational rateRational = get_frame_rate(pktStream);
                        if (rateRational.den != 0)
                        {
                            videoTrack->frame_rate = (uint32_t)(1000 * (int64_t)(rateRational.num) / (int64_t)(rateRational.den));
                        }
                    }
                    videoTrack->TimeScale = (videoTrack->frame_rate < 23970) ? 1001 : 1000;
                }
                /* Bei Containern mit mehreren Tonspuren liefert der Demuxer nach einem
                 * Tonspurwechsel noch gepufferte Pakete der zuvor aktiven Spur. Deren Id
                 * ist beim Manager bereits als Tonspur registriert und darf nicht als
                 * Ad-Splice-Streamwechsel gelten (sonst wird die gewaehlte Spur
                 * zurueckgeschrieben und die alte wieder aktiviert). */
                bool pidIsKnownAudioTrack = false;
                if (audioTrack && audioTrack->AVIdx == cAVIdx && audioTrack->Id != pid &&
                    get_codecpar(pktStream)->codec_type == AVMEDIA_TYPE_AUDIO &&
                    context->manager->audio)
                {
                    Track_t *mgrTracks = NULL;
                    int32_t mgrTrackCount = 0;
                    context->manager->audio->Command(context, MANAGER_REF_LIST, &mgrTracks);
                    context->manager->audio->Command(context, MANAGER_REF_LIST_SIZE, &mgrTrackCount);
                    if (mgrTracks && mgrTrackCount)
                    {
                        int32_t k;
                        for (k = 0; k < mgrTrackCount; ++k)
                        {
                            if (mgrTracks[k].AVIdx == cAVIdx && mgrTracks[k].Id == pid)
                            {
                                pidIsKnownAudioTrack = true;
                                break;
                            }
                        }
                    }
                }
                if (!pidIsKnownAudioTrack && audioTrack && audioTrack->AVIdx == cAVIdx && audioTrack->Id != pid &&
                    get_codecpar(pktStream)->codec_type == AVMEDIA_TYPE_AUDIO)
                {
                    int32_t oldId = audioTrack->Id;
                    int32_t oldCodecId = audioTrack->stream ? (int32_t)get_codecpar((AVStream*)audioTrack->stream)->codec_id : -1;

                    audioTrack->Id = pid;
                    audioTrack->stream = (void*)pktStream;
                    pktStream->discard = AVDISCARD_DEFAULT;

                    /* Der Software-Decode-Pfad (inject_as_pcm, aktiv bei -a/-d/-l) haelt
                     * einen langlebigen AVCodecContext, der nur einmal beim initialen
                     * Track-Setup gegen den damaligen AVStream geoeffnet wurde. Ohne
                     * Neuoeffnung gegen den hier frisch zugewiesenen Stream werden
                     * Pakete mit ggf. geaenderter Codec-Config (z.B. LATM/LOAS-Extradata
                     * bei einem Ad-Splice) durch einen dafuer nicht mehr passenden
                     * Decoder-Kontext geschickt - Ton bleibt fuer mehrere Sekunden aus
                     * oder verzerrt, ohne dass ein Fehler geloggt wird. */
                    if (g_verbose_logging)
                    {
                        FILE *arlog = fopen("/tmp/exteplayer3_audio_reinit.log", "a");
                        if (arlog)
                        {
                            fprintf(arlog, "%ld AUDIO_ID_SWITCH oldId=%d newId=%d oldCodecId=%d newCodecId=%d inject_as_pcm=%d\n",
                                    (long)time(NULL), oldId, pid, oldCodecId,
                                    (int32_t)get_codecpar(pktStream)->codec_id, audioTrack->inject_as_pcm);
                            fclose(arlog);
                        }
                    }

                    if (audioTrack->inject_as_pcm == 1 || audioTrack->transcode)
                    {
                        AVCodecContext *newCodecCtx = wrapped_avcodec_get_context(cAVIdx, pktStream);
                        const AVCodec *codec = newCodecCtx ? avcodec_find_decoder(get_codecpar(pktStream)->codec_id) : NULL;
                        int openRet = -1;

                        if (newCodecCtx && codec)
                        {
                            openRet = avcodec_open2(newCodecCtx, codec, NULL);
                            if (0 == openRet)
                            {
                                audioTrack->avCodecCtx = newCodecCtx;
                                restart_audio_resampling = 1;
                            }
                        }

                        if (g_verbose_logging)
                        {
                            FILE *arlog = fopen("/tmp/exteplayer3_audio_reinit.log", "a");
                            if (arlog)
                            {
                                fprintf(arlog, "%ld AUDIO_CODEC_REINIT newCodecCtx=%p codec=%p codecName=%s openRet=%d restart_audio_resampling=%d\n",
                                        (long)time(NULL), (void*)newCodecCtx, (void*)codec,
                                        codec ? codec->name : "-", openRet, restart_audio_resampling);
                                fclose(arlog);
                            }
                        }
                    }
                }
            }

            ffmpeg_printf(200, "packet.size %d - index %d\n", packet.size, pid);

            if (cAVIdx == 0 &&
#ifdef HAVE_KEYFRAME_TRICK
                !trickSpeed &&
#endif
                avContextTab[0]->streams[packet.stream_index]->discard != AVDISCARD_ALL)
            {
                AVStream *st = avContextTab[0]->streams[packet.stream_index];
                int64_t ts = packet.pts != AV_NOPTS_VALUE ? packet.pts : packet.dts;
                int64_t t_us = AV_NOPTS_VALUE;

                if (ts != AV_NOPTS_VALUE)
                {
                    t_us = av_rescale_q(ts, st->time_base, AV_TIME_BASE_Q);
                    if (avContextTab[0]->start_time != AV_NOPTS_VALUE)
                        t_us -= avContextTab[0]->start_time;
                }
                int is_video_pkt = (videoTrack && videoTrack->AVIdx == 0 && videoTrack->Id == pid &&
                                    get_codecpar(pktStream)->codec_type == AVMEDIA_TYPE_VIDEO);
                int fakeRangeDrop = fake_range_packet(&fakeRange, t_us,
                                                      videoTrack != NULL && videoTrack->AVIdx == 0,
                                                      is_video_pkt,
                                                      (packet.flags & AV_PKT_FLAG_KEY) != 0);
                if (fakeRangeDrop)
                {
                    wrapped_packet_unref(&packet);
                    if (fakeRangeDrop == 2 &&
                        avformat_seek_file(avContextTab[0], -1, INT64_MIN, 0, INT64_MAX, AVSEEK_FLAG_BYTE) < 0)
                        ffmpeg_err("seek to the start failed\n");
                    releaseMutex(__FILE__, __FUNCTION__,__LINE__);
                    continue;
                }
            }

#ifdef HAVE_KEYFRAME_TRICK
            if (trickSpeed && trickSought && trickCheckUs != AV_NOPTS_VALUE && cAVIdx == 0)
            {
                AVStream *st = avContextTab[0]->streams[packet.stream_index];
                int64_t t = packet.pts != AV_NOPTS_VALUE ? packet.pts : packet.dts;

                if (t != AV_NOPTS_VALUE)
                {
                    int64_t want = trickCheckUs;

                    t = av_rescale_q(t, st->time_base, AV_TIME_BASE_Q);
                    if (avContextTab[0]->start_time != AV_NOPTS_VALUE)
                        t -= avContextTab[0]->start_time;
                    if (trick_landing(t))
                    {
                        ffmpeg_err("trick: step to %"PRId64" us landed at %"PRId64" us: the server sent data "
                                   "before the range, this input is not wound\n", want, t);
                        trickUnwindable = true;
                        trickDueUs = INT64_MAX;
                        trickStep = true;
                        trickSought = false;
                        E2iSendMsg("{\"PLAYBACK_TRICK_FAILED\":{\"dir\":%d}}\n", trickSpeed > 0 ? 1 : -1);
                        if (ffmpeg_trick_lost_cb)
                            ffmpeg_trick_lost_cb();
                        wrapped_packet_unref(&packet);
                        releaseMutex(__FILE__, __FUNCTION__,__LINE__);
                        continue;
                    }
                }
            }
            if (trickSpeed && !(videoTrack && (videoTrack->AVIdx == cAVIdx) && (videoTrack->Id == pid) &&
                get_codecpar(pktStream)->codec_type == AVMEDIA_TYPE_VIDEO))
            {
                wrapped_packet_unref(&packet);
                releaseMutex(__FILE__, __FUNCTION__,__LINE__);
                continue;
            }
#endif

            /* Bei einem Segment-/Discontinuity-Uebergang kann der Demuxer einem neuen
             * Stream zufaellig dieselbe ->id wie ein zuvor bekannter Track vergeben
             * (z.B. Video-id == alte Audio-id). Ohne diese Typ-Pruefung wuerden dann
             * Video- oder Metadaten-Pakete faelschlich als Audio (oder umgekehrt)
             * geroutet und an den falschen Decoder geschickt - dort werden sie als
             * ungueltige Daten abgelehnt (AVERROR_INVALIDDATA), Ton/Bild setzen aus. */
            if (videoTrack && (videoTrack->AVIdx == cAVIdx) && (videoTrack->Id == pid) &&
                get_codecpar(avContextTab[cAVIdx]->streams[packet.stream_index])->codec_type == AVMEDIA_TYPE_VIDEO)
            {
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(56, 34, 100)
                AVCodecContext *codec_context = videoTrack->avCodecCtx;
                if (codec_context && codec_context->codec_id == AV_CODEC_ID_MPEG4 && NULL != mpeg4p2_context)
                {
                    mpeg4p2_write_packet(context, mpeg4p2_context, videoTrack, &currentVideoPts, &latestPts, &packet);
                    latest_pts_publish();
                    update_max_injected_pts(latestPts);
                }
                else
#endif
#ifdef HAVE_FLV2MPEG4_CONVERTER
                if (get_codecpar(avContextTab[cAVIdx]->streams[packet.stream_index])->codec_id == AV_CODEC_ID_FLV1 &&
                    0 == memcmp(videoTrack->Encoding, "V_MPEG4", 7) )
                {
                    flv2mpeg4_write_packet(context, &flv2mpeg4_context, videoTrack, &currentVideoPts, &latestPts, &packet);
                    latest_pts_publish();
                    update_max_injected_pts(latestPts);
                }
                else
#endif
                {
                    bool skipPacket = false;
                    int64_t rawVideoPts = calcPts(pktStream, packet.pts);
                    /* Bei Werbeblocken mit reinem Logo+Ton (kein echtes
                     * Videobild, nur Audio laeuft) bleibt der Video-Hardware-
                     * Puffer bis zu 1,5 Minuten unberuehrt stehen. Kommt danach
                     * das erste echte Videopaket, versucht der Broadcom-Parser
                     * (aeltere Treiber) es an den alten Pufferinhalt
                     * anzuhaengen und crasht mit "video PE" -> dauerhaftes
                     * Schwarzbild (dmesg-bestaetigt). Kein Codepfad setzte bisher
                     * nach einer langen Video-Pause ein OUTPUT_CLEAR ab (nur bei
                     * Seek/Loop/DASH-Tonspurwechsel) - das erzwingt per
                     * VIDEO_CLEAR_BUFFER zugleich einen Writer-Reset, der den
                     * naechsten Keyframe wieder mit frischem SPS/PPS ausstattet
                     * (sps_pps_in_stream wird sonst nur einmal beim Stream-Start
                     * zurueckgesetzt, siehe h264.c). Gleiche Schwelle wie die
                     * bestehende Freeze-Erkennung (AV_DELTA_FREEZE_GAP_SECONDS).
                     * time(NULL) hier bewusst vermeiden: auf manchen Boxen
                     * (32-Bit-Zeit-Kernel mit 64-Bit-time_t-Userspace) schreibt
                     * der rohe clock_gettime-Syscall im glibc-Compat-Wrapper nur
                     * das alte 8-Byte-timespec, die oberen 4 Byte von tv_sec
                     * werden dadurch mit den Nanosekunden ueberschrieben --
                     * time(NULL) springt bei jedem Aufruf um Milliarden, die
                     * Differenz ist praktisch immer > 15s. Ergebnis: OUTPUT_CLEAR
                     * feuert auf jedem einzelnen Videopaket, Dauerschwarzbild.
                     * Stattdessen dieselbe monotone Mikrosekunden-Uhr wie bei
                     * der AV-Delta-Frische-Pruefung verwenden, komplett
                     * unabhaengig von time_t. */
                    int64_t nowUsForGapCheck = av_gettime_relative();
                    /* Vor resolveAndCachePtsOffset() sichern, da der Aufruf
                     * lastGoodVideoPtsMonoUs per Pointer sofort auf "jetzt"
                     * weiterschreibt -- fuer den Pause-Vergleich weiter unten
                     * wird aber der ALTE Wert (letztes gutes Paket vor der
                     * aktuellen Luecke) gebraucht. */
                    int64_t prevGoodVideoPtsMonoUs = lastGoodVideoPtsMonoUs;
                    bool videoWasLongGapBefore = (lastGoodVideoPtsMonoUs > 0) &&
                            ((nowUsForGapCheck - lastGoodVideoPtsMonoUs) >
                             (AV_DELTA_FREEZE_GAP_SECONDS * 1000000LL));
                    currentVideoPts = videoTrack->pts = pts = resolveAndCachePtsOffset(
                            videoPtsOffsetCache, PTS_OFFSET_CACHE_SIZE, (void*)pktStream,
                            rawVideoPts, &lastGoodVideoPts, &videoCacheNextSlot, "VIDEO",
                            0, lastGoodAudioPts, packetCounterAtLastGoodAudioPts,
                            lastGoodAudioPtsMonoUs,
                            lastGoodAudioPtsTrusted,
                            totalPacketCounter, &packetCounterAtLastGoodVideoPts,
                            &lastGoodVideoPtsWallClock,
                            &lastGoodVideoPtsMonoUs,
                            &lastGoodVideoPtsTrusted,
                            &sessionBasePts,
                            use_custom_io[cAVIdx] != 0,
                            &videoJustSeeked);
                    /* Andere OUTPUT_CLEAR-Stellen (Seek, DASH-Live-Tonspurwechsel)
                     * pruefen isPlaying/isSeeking direkt vor dem Command()-Aufruf
                     * erneut -- sonst kann ein parallel laufender Stop/Zap-Teardown
                     * auf demselben Video-Device im Treiber mit diesem OUTPUT_CLEAR
                     * kollidieren (beobachtet: Kernel-Oops im FFMPEGThread selbst
                     * beim Wegzappen mitten in einer Logo+Ton-Luecke, exteplayer3
                     * blieb danach unkillbar haengen). Gleiche Absicherung hier
                     * uebernehmen. */
                    bool gapExplainedByPause = context->playback->isPaused ||
                        (__atomic_load_n(&g_lastPlaybackContinueMonoUs, __ATOMIC_ACQUIRE) > prevGoodVideoPtsMonoUs);
                    if (videoWasLongGapBefore && !gapExplainedByPause &&
#ifdef HAVE_KEYFRAME_TRICK
                        !trickSpeed &&
#endif
                        currentVideoPts != INVALID_PTS_VALUE &&
                        context->playback->isPlaying && !context->playback->isSeeking)
                    {
                        context->output->Command(context, OUTPUT_CLEAR, "video");
                        if (g_verbose_logging)
                        {
                            RAW_DEBUG_LOG("[exteplayer3] Video resumed after long gap -- forced OUTPUT_CLEAR to avoid stale decoder buffer / fresh SPS-PPS\n");
                        }
                    }
                    videoTrack->dts = dts = lookupCachedPtsOffset(
                            videoPtsOffsetCache, PTS_OFFSET_CACHE_SIZE, (void*)pktStream,
                            calcPts(pktStream, packet.dts));

                    if ((currentVideoPts != INVALID_PTS_VALUE) && (currentVideoPts > latestPts))
                    {
                        latestPts = currentVideoPts;
                        latest_pts_publish();
                        update_max_injected_pts(latestPts);
                    }
                    
#ifdef HAVE_KEYFRAME_TRICK
                    if (!trickSpeed && cAVIdx == 0 && (packet.flags & AV_PKT_FLAG_KEY) && packet.pos >= 0 &&
                        pts != INVALID_PTS_VALUE)
                    {
                        read_key_add(pts, packet.pos);
                    }
                    if (seekWaitVideoKey)
                    {
                        if (!(packet.flags & AV_PKT_FLAG_KEY))
                            seekVideoSkipped++;
                        if ((packet.flags & AV_PKT_FLAG_KEY) || seekVideoSkipped > 250)
                        {
                            seekWaitVideoKey = false;
                            seekVideoKeyPts = pts;
                            ffmpeg_printf(10, "first video %s after the seek, pts %"PRId64"\n", seekVideoSkipped > 250 ? "packet" : "keyframe", pts);
                        }
                        else
                        {
                            skipPacket = true;
                        }
                    }
#endif
                    if (context->playback->isTSLiveMode)
                    {
                        if (dts != INVALID_PTS_VALUE)
                        {   
                            if (dts > lastVideoDts)
                            {
                                lastVideoDts = dts;
                            }
                            else
                            {
                                // skip already injected VIDEO packet
                                ffmpeg_printf(200, "skip already injected VIDEO packet\n");
                                skipPacket = true;
                            }
                        }
                        else
                        {
                            // skip VIDEO packet with unknown DTS
                            ffmpeg_printf(200, "skip VIDEO packet with unknown DTS\n");
                            skipPacket = true;
                        }
                    }

                    /* Diagnose (siehe g_videoPacketsDiscardedDup oben): jeder
                     * hier verworfene Frame zaehlt in die Pipeline-Summe,
                     * Detailwerte aber hoechstens alle 2s, sonst flutet ein
                     * dauerhafter Stillstand (ein verworfenes Paket pro
                     * Frame) das Log. */
                    if (g_verbose_logging && skipPacket)
                    {
                        g_videoPacketsDiscardedDup++;
                        int64_t nowUsForDiscardLog = av_gettime_relative();
                        if ((nowUsForDiscardLog - g_lastVideoDiscardLogMonoUs) > 2000000LL)
                        {
                            g_lastVideoDiscardLogMonoUs = nowUsForDiscardLog;
                            FILE *vdlog = fopen("/tmp/exteplayer3_video_discard.log", "a");
                            if (vdlog)
                            {
                                fprintf(vdlog, "%ld VIDEO_DISCARD_DUP dts=%lld lastVideoDts=%lld pts=%lld\n",
                                        (long)time(NULL), (long long)dts, (long long)lastVideoDts, (long long)pts);
                                fclose(vdlog);
                            }
                        }
                    }

                    if (skipPacket)
                    {
                        wrapped_packet_unref(&packet);
                        releaseMutex(__FILE__, __FUNCTION__,__LINE__);
                        continue;
                    }

                    ffmpeg_printf(200, "VideoTrack index = %d %"PRId64"\n",pid, currentVideoPts);

#ifdef HAVE_KEYFRAME_TRICK
                    if (trickSpeed && !trickSought)
                    {
                        ffmpeg_printf(20, "trick: packet %"PRId64" from before the seek dropped\n", pts);
                        wrapped_packet_unref(&packet);
                        releaseMutex(__FILE__, __FUNCTION__,__LINE__);
                        continue;
                    }
                    if (trickSpeed && pts != INVALID_PTS_VALUE &&
                        (trickSpeed > 0 ? pts <= trickKeyPts : pts >= trickKeyPts))
                    {
                        ffmpeg_printf(10, "trick: keyframe %"PRId64" not beyond %"PRId64"\n", pts, trickKeyPts);
                        trickStep = true;
                        trickUseBytes = true;
                        if (trickMiss < 12)
                            trickMiss++;
                        if (++trickMissRun > 8)
                        {
                            ffmpeg_printf(10, "trick: no keyframe beyond %"PRId64"\n", trickKeyPts);
                            trickDueUs = INT64_MAX;
                            E2iSendMsg("{\"PLAYBACK_TRICK_END\":{\"dir\":%d}}\n", trickSpeed > 0 ? 1 : -1);
                        }
                        wrapped_packet_unref(&packet);
                        releaseMutex(__FILE__, __FUNCTION__,__LINE__);
                        continue;
                    }
                    if (trickSpeed > 0 && pts != INVALID_PTS_VALUE && trickReadOnPts != INVALID_PTS_VALUE &&
                        pts < trickReadOnPts)
                    {
                        ffmpeg_printf(20, "trick: keyframe %"PRId64" read over\n", pts);
                        seekWaitVideoKey = true;
                        seekVideoSkipped = 0;
                        wrapped_packet_unref(&packet);
                        releaseMutex(__FILE__, __FUNCTION__,__LINE__);
                        continue;
                    }
                    if (trickSpeed)
                    {
                        trickMissRun = 0;
                        if (trickMiss > 0)
                            trickMiss--;
                        int64_t dist = (pts == INVALID_PTS_VALUE) ? 0 : (pts - trickAnchorPts) * (trickSpeed > 0 ? 1 : -1);
                        if (dist < 0)
                        {
                            dist = 0;
                        }
                        if (trickFirst)
                        {
                            int64_t cap = (int64_t)abs(trickSpeed) * TRICK_STEP_90K;
                            if (pts != INVALID_PTS_VALUE && dist > cap)
                            {
                                trickAnchorPts = pts - (trickSpeed > 0 ? cap : -cap);
                                dist = cap;
                            }
                            trickFirst = false;
                        }
                        dist /= abs(trickSpeed);
                        if (pts != INVALID_PTS_VALUE)
                        {
                            trickKeyPts = pts;
                        }
                        trickKeyPos = packet.pos;
                        trickKeyPosPts = trickKeyPts;
                        trickOutPts = pts = dts = (trickBasePts + dist) & 0x1FFFFFFFFLL;
                        trickDueUs = trickStartUs + av_rescale(dist, 1000000LL, 90000);
                        trick_shown_add(trickOutPts, trickKeyPts, trickKeyPos);
                        trickStep = true;
                        trickSought = false;
                        ffmpeg_printf(10, "trick: keyframe %"PRId64" as %"PRId64"\n", trickKeyPts, pts);
                    }
#endif

                    avOut.data       = packet.data;
                    avOut.len        = packet.size;
                    avOut.pts        = pts;
                    avOut.dts        = dts;
                    /* Aktuelle Extradata direkt vom Stream des Pakets uebernehmen
                     * (skyjet18 86e523e): verhindert Use-after-Free bei HLS-Codec-
                     * oder PID-Wechsel nach einer Discontinuity. */
                    videoTrack->extraData = get_codecpar(pktStream)->extradata;
                    videoTrack->extraSize = get_codecpar(pktStream)->extradata_size;
                    avOut.extradata  = videoTrack->extraData;
                    avOut.extralen   = videoTrack->extraSize;
                    avOut.frameRate  = videoTrack->frame_rate;
                    avOut.timeScale  = videoTrack->TimeScale;
                    avOut.width      = videoTrack->width;
                    avOut.height     = videoTrack->height;
                    avOut.type       = "video";
                    avOut.infoFlags  = 0;
                    
                    if (avContextTab[cAVIdx]->iformat->flags & AVFMT_TS_DISCONT)
                    {
                        avOut.infoFlags |= WRITER_INFO_TS_CONTAINER; // TS container
                    }
                    if (get_codecpar(pktStream)->codec_id == AV_CODEC_ID_HEVC &&
                        get_codecpar(pktStream)->color_trc == AVCOL_TRC_ARIB_STD_B67)
                    {
                        avOut.infoFlags |= WRITER_INFO_HLG_SEI;
                    }
                    if (g_verbose_logging && get_codecpar(pktStream)->codec_id == AV_CODEC_ID_HEVC &&
                        g_videoPacketsWritten < 3)
                    {
                        printf("{\"log\":\"HEVC pkt #%lld: key=%d color_trc=%d hlg_sei=%d\"}\n",
                               (long long)g_videoPacketsWritten + 1,
                               (packet.flags & AV_PKT_FLAG_KEY) ? 1 : 0,
                               (int)get_codecpar(pktStream)->color_trc,
                               (avOut.infoFlags & WRITER_INFO_HLG_SEI) ? 1 : 0);
                    }

                    /* INVALID_PTS_VALUE (0x200000000, ein Bit ueber der 33-Bit-PES-
                     * PTS-Grenze) NIE an die Hardware schreiben: wird der Wert beim
                     * Aufbau des PES-Headers auf 33 Bit gekuerzt, wird daraus PTS=0
                     * - ein scheinbar gueltiger, aber komplett falscher Zeitstempel,
                     * der die AV-Sync-Engine mit einem riesigen Ruecksprung
                     * konfrontiert (fuehrt zu Standbild). Paket lieber
                     * ueberspringen als mit Fantasie-PTS schreiben. */
                    if (pts != INVALID_PTS_VALUE)
                    {
                        ls_on_video(context, pts);
                        if (Write(context->output->video->Write, context, &avOut, pts, packetStamp) < 0)
                        {
                            ffmpeg_err("writing data to video device failed\n");
                        }
                        else if (g_verbose_logging)
                        {
                            g_videoPacketsWritten++;
                            g_videoBytesWritten += avOut.len;
                        }
                    }
                }
            }
            else if (audioTrack && (audioTrack->AVIdx == cAVIdx) && (audioTrack->Id == pid) &&
                     get_codecpar(avContextTab[cAVIdx]->streams[packet.stream_index])->codec_type == AVMEDIA_TYPE_AUDIO)
            {
                uint8_t skipPacket = 0;
                int64_t rawAudioPts = calcPts(pktStream, packet.pts);
                currentAudioPts = audioTrack->pts = pts = resolveAndCachePtsOffset(
                        audioPtsOffsetCache, PTS_OFFSET_CACHE_SIZE, (void*)pktStream,
                        rawAudioPts, &lastGoodAudioPts, &audioCacheNextSlot, "AUDIO",
                        1, lastGoodVideoPts, packetCounterAtLastGoodVideoPts,
                        lastGoodVideoPtsMonoUs,
                        lastGoodVideoPtsTrusted,
                        totalPacketCounter, &packetCounterAtLastGoodAudioPts,
                        &lastGoodAudioPtsWallClock,
                        &lastGoodAudioPtsMonoUs,
                        &lastGoodAudioPtsTrusted,
                        &sessionBasePts,
                        /* Bei inject_as_pcm liefert der Decoder unten gleich
                         * nochmal einen PTS fuer dasselbe Paket - hier also nur
                         * cachen/dts-Lookup versorgen, das eigentliche Lernen
                         * erst mit dem dekodierten Wert. */
                        (use_custom_io[cAVIdx] != 0) || (audioTrack->inject_as_pcm == 1),
                        &audioJustSeeked);
                if (currentAudioPts != INVALID_PTS_VALUE) ls_set_pts(&ls_last_a, currentAudioPts);
                dts = lookupCachedPtsOffset(
                        audioPtsOffsetCache, PTS_OFFSET_CACHE_SIZE, (void*)pktStream,
                        calcPts(pktStream, packet.dts));

                if ((currentAudioPts != INVALID_PTS_VALUE) && (currentAudioPts > latestPts) && (!videoTrack))
                {
                    latestPts = currentAudioPts;
                    latest_pts_publish();
                    update_max_injected_pts(latestPts);
                }
                
                if (context->playback->isTSLiveMode)
                {
                    if (dts != INVALID_PTS_VALUE)
                    {
                        if (dts > lastAudioDts)
                        {
                            lastAudioDts = dts;
                        }
                        else
                        {
                            // skip already injected AUDIO packet
                            ffmpeg_printf(200, "skip already injected AUDIO packet\n");
                            skipPacket = 1;
                        }
                    }
                    else
                    {
                        // skip AUDIO packet with unknown PTS
                        ffmpeg_printf(200, "skip AUDIO packet with unknown PTS\n");
                        skipPacket = 1;
                    }
                }
                
                if (skipPacket)
                {
                    wrapped_packet_unref(&packet);
                    releaseMutex(__FILE__, __FUNCTION__,__LINE__);
                    continue;
                }

                if (audioTrack->inject_raw_pcm != 1 && audioTrack->inject_as_pcm != 1 && !audioTrack->transcode &&
                    packet.data && packet.size > 0)
                {
                    audio_live_header_channels(audioTrack->Id, audioTrack->stream, audioTrack->channels,
                                               packet.data, (size_t)packet.size);
                }

                if (audioTrack->inject_raw_pcm != 1 && audioTrack->inject_as_pcm != 1 && !audioTrack->transcode &&
                    (get_codecpar(audioTrack->stream)->codec_id == AV_CODEC_ID_AAC ||
                     get_codecpar(audioTrack->stream)->codec_id == AV_CODEC_ID_AAC_LATM))
                {
                    pts = aac_pts_dejitter(&aacPtsDejitter, &packet, audioTrack->stream, audioTrack->Id, cAVIdx, pts);
                }

                pcmPrivateData_t pcmExtradata;
                memset(&pcmExtradata, 0, sizeof(pcmExtradata));
#if HAVE_CH_LAYOUT
                pcmExtradata.channels              = get_codecpar(audioTrack->stream)->ch_layout.nb_channels;
#else
                pcmExtradata.channels              = get_codecpar(audioTrack->stream)->channels;
#endif
                pcmExtradata.bits_per_coded_sample = get_codecpar(audioTrack->stream)->bits_per_coded_sample;
                pcmExtradata.sample_rate           = get_codecpar(audioTrack->stream)->sample_rate;
                pcmExtradata.bit_rate              = get_codecpar(audioTrack->stream)->bit_rate;
                pcmExtradata.block_align           = get_codecpar(audioTrack->stream)->block_align;
                pcmExtradata.frame_size            = get_codecpar(audioTrack->stream)->frame_size;

                pcmExtradata.codec_id              = get_codecpar(audioTrack->stream)->codec_id;
                pcmExtradata.bResampling           = restart_audio_resampling;
                
                uint8_t *pAudioExtradata    = get_codecpar(audioTrack->stream)->extradata;
                uint32_t audioExtradataSize = get_codecpar(audioTrack->stream)->extradata_size;
                    
                ffmpeg_printf(200, "AudioTrack index = %d\n",pid);
                if (audioTranscoder.stream && !audioTrack->transcode)
                    AudioTranscoderClose(&audioTranscoder);
                if (audioTrack->inject_raw_pcm == 1)
                {
                    ffmpeg_printf(200,"write audio raw pcm\n");
                    restart_audio_resampling = 0;

                    avOut.data       = packet.data;
                    avOut.len        = packet.size;
                    avOut.pts        = pts;
                    avOut.extradata  = (uint8_t *) &pcmExtradata;
                    avOut.extralen   = sizeof(pcmExtradata);
                    avOut.frameRate  = 0;
                    avOut.timeScale  = 0;
                    avOut.width      = 0;
                    avOut.height     = 0;
                    avOut.type       = "audio";

                    /* Anders als Video darf ein fehlender/ungueltiger PTS bei Audio
                     * NICHT zum Verwerfen des ganzen Pakets fuehren: bei MPEG-TS/HLS
                     * traegt oft nur das erste Audio-Frame eines PES-Pakets einen
                     * echten Zeitstempel, alle folgenden Frames im selben Paket haben
                     * keinen eigenen (AV_NOPTS_VALUE -> INVALID_PTS_VALUE). Die
                     * Hardware ignoriert einen ungueltigen PTS ohnehin und spielt
                     * einfach fortlaufend weiter - wurden diese Pakete verworfen statt
                     * nur mit unklarem Zeitstempel geschrieben, entstanden haeufige
                     * Aussetzer im Audiostrom (hoerbar als durchgehend verzerrter/
                     * "knatternder" Ton, u.a. bei AAC-Streams ueber HLS beobachtet). */
                    if (Write(context->output->audio->Write, context, &avOut, pts, packetStamp) < 0)
                    {
                        ffmpeg_err("(raw pcm) writing data to audio device failed\n");
                    }
                }
                else if ((audioTrack->inject_as_pcm == 1 || audioTrack->transcode) && audioTrack->avCodecCtx)
                {
                    AVCodecContext *c = audioTrack->avCodecCtx;

                    /* restart_audio_resampling wird bewusst NICHT hier schon auf 0
                     * zurueckgesetzt: landet ein Sprung mitten in einem DTS-HD-Asset,
                     * kann das erste gelesene Paket mit AVERROR_INVALIDDATA
                     * fehlschlagen (siehe unten), ohne dass ein Frame erzeugt wurde.
                     * Wuerde das Flag hier schon geloescht, wuerde das naechste,
                     * eigentlich intakte Paket faelschlich mit bResampling=0 an
                     * pcm.c ausgeliefert und der alte Vor-Sprung-Zeitstempel bliebe
                     * aktiv. Zurueckgesetzt wird es erst weiter unten, nachdem ein
                     * Frame tatsaechlich erfolgreich geschrieben wurde. */
                    if (restart_audio_resampling)
                    {
                        if (swr)
                        {
                            swr_free(&swr);
                            swr = NULL;
                        }
                        if (decoded_frame)
                        {
                            wrapped_frame_free(&decoded_frame);
                            decoded_frame = NULL;
                        }
                        if (audioTranscoder.stream)
                            AudioTranscoderClose(&audioTranscoder);
                    }
#if (LIBAVFORMAT_VERSION_MAJOR > 57) || ((LIBAVFORMAT_VERSION_MAJOR == 57) && (LIBAVFORMAT_VERSION_MINOR > 32))
                    while (packet.size > 0 || (!packet.size && !packet.data)) 
#else
                    while(packet.size > 0)
#endif
                    {
                        if(do_seek_target_seconds || do_seek_target_bytes)
                        {
                            break;
                        }
                        {
                            Track_t *selected = NULL;
                            context->manager->audio->Command(context, MANAGER_GET_TRACK, &selected);
                            if (!selected || selected->avCodecCtx != c)
                                break;
                            audioTrack = selected;
                        }
                        
                        if (!decoded_frame)
                        {
                            decoded_frame = wrapped_frame_alloc();
                            if (!decoded_frame)
                            {
                                ffmpeg_err("out of memory\n");
                                exit(1);
                            }
                        } 
                        else
                        {
                            wrapped_frame_unref(decoded_frame);
                        }
#if (LIBAVFORMAT_VERSION_MAJOR > 57) || ((LIBAVFORMAT_VERSION_MAJOR == 57) && (LIBAVFORMAT_VERSION_MINOR > 32))
                        int ret = avcodec_send_packet(c, &packet);
                        if (ret < 0 && ret != AVERROR(EAGAIN) && ret != AVERROR_EOF)
                        {
                            if (g_verbose_logging)
                            {
                                FILE *arlog = fopen("/tmp/exteplayer3_audio_reinit.log", "a");
                                if (arlog)
                                {
#if HAVE_CH_LAYOUT
                                    int32_t logChannels = c->ch_layout.nb_channels;
#else
                                    int32_t logChannels = c->channels;
#endif
                                    fprintf(arlog,
                                        "%ld AUDIO_SEND_PACKET_ERR ret=%d pktSize=%d ctxSampleRate=%d ctxChannels=%d "
                                        "ctxExtradataSize=%d dataHead=%02x%02x%02x%02x%02x%02x%02x%02x\n",
                                        (long)time(NULL), ret, packet.size,
                                        c->sample_rate, logChannels, c->extradata_size,
                                        packet.size > 0 ? packet.data[0] : 0,
                                        packet.size > 1 ? packet.data[1] : 0,
                                        packet.size > 2 ? packet.data[2] : 0,
                                        packet.size > 3 ? packet.data[3] : 0,
                                        packet.size > 4 ? packet.data[4] : 0,
                                        packet.size > 5 ? packet.data[5] : 0,
                                        packet.size > 6 ? packet.data[6] : 0,
                                        packet.size > 7 ? packet.data[7] : 0);
                                    fclose(arlog);
                                }
                            }
                            restart_audio_resampling = 1;
                            break;
                        }

                        if (ret >= 0)
                        {
                            packet.size = 0;
                        }

                        ret = avcodec_receive_frame(c, decoded_frame);
                        if (ret < 0)
                        {
                            if (ret != AVERROR(EAGAIN) && ret != AVERROR_EOF)
                            {
                                if (g_verbose_logging)
                                {
                                    FILE *arlog = fopen("/tmp/exteplayer3_audio_reinit.log", "a");
                                    if (arlog)
                                    {
                                        fprintf(arlog, "%ld AUDIO_RECEIVE_FRAME_ERR ret=%d\n", (long)time(NULL), ret);
                                        fclose(arlog);
                                    }
                                }
                                restart_audio_resampling = 1;
                                break;
                            }
                            else
                            {
                                continue;
                            }
                        }
#else
                        int32_t got_frame = 0;
                        int32_t len = avcodec_decode_audio4(c, decoded_frame, &got_frame, &packet);
                        if (len < 0) 
                        {
                            ffmpeg_err("avcodec_decode_audio4: %d\n", len);
                            break;
                        }

                        packet.data += len;
                        packet.size -= len;
                        
                        if (!got_frame)
                        {
                            continue;
                        }
#endif
                        {
#if HAVE_CH_LAYOUT
                            int dec_ch = decoded_frame->ch_layout.nb_channels;
#else
                            int dec_ch = decoded_frame->channels;
#endif
                            if (dec_ch > 0)
                            {
                                audio_live_frame(audioTrack->Id, dec_ch, audioTrack->channels);
                            }
                        }
                        if (audioTrack->transcode)
                        {
                            int64_t best_ts = wrapped_frame_get_best_effort_timestamp(decoded_frame);
                            int64_t frame_pts = (best_ts != (int64_t)AV_NOPTS_VALUE)
                                ? lookupCachedPtsOffset(audioPtsOffsetCache, PTS_OFFSET_CACHE_SIZE,
                                                        (void *)pktStream, calcPts(pktStream, best_ts))
                                : (int64_t)INVALID_PTS_VALUE;
                            if (AudioTranscoderProcess(&audioTranscoder, context, audioTrack, decoded_frame,
                                                       frame_pts, pts, packetStamp) < 0)
                                break;
                            restart_audio_resampling = 0;
                            continue;
                        }
                        int32_t e = 0;
                        if (!swr) 
                        {
                            if(insert_pcm_as_lpcm)
                            {
                                out_sample_rate = 48000;
                            }
                            else
                            {
                                int32_t rates[] = { 48000, 96000, 192000, 44100, 88200, 176400, 0 };
                                int32_t *rate = rates;
                                int32_t in_rate = c->sample_rate;
                                while (*rate && ((*rate / in_rate) * in_rate != *rate) && (in_rate / *rate) * *rate != in_rate)
                                {
                                    rate++;
                                }
                                out_sample_rate = *rate ? *rate : 44100;
                            }

                            swr = swr_alloc();
#if HAVE_CH_LAYOUT
                            out_channels = c->ch_layout.nb_channels;
                            if( !av_channel_layout_check(&c->ch_layout) )
                            {
                                av_channel_layout_default( &c->ch_layout, out_channels );
                            }

                            av_channel_layout_copy(&out_channel_layout, &c->ch_layout);
#else
                            out_channels = c->channels;

                            if (c->channel_layout == 0)
                            {
                                c->channel_layout = av_get_default_channel_layout( c->channels );
                            }
                            out_channel_layout = c->channel_layout;
#endif

                            uint8_t downmix = stereo_software_decoder && out_channels > 2 ? 1 : 0;
#ifdef __sh__
                            // player2 won't play mono
                            if (out_channel_layout == AV_CH_LAYOUT_MONO)
                            {
                                downmix = 1;
                            }
#endif

#if HAVE_CH_LAYOUT
                            if(downmix)
                            {
                                av_channel_layout_default(&out_channel_layout, 2);
                                out_channels = 2;
                            }

                            av_opt_set_chlayout(swr, "in_chlayout", &c->ch_layout,	0);
                            av_opt_set_chlayout(swr, "out_chlayout", &out_channel_layout,	0);
#else
                            if(downmix)
                            {
                                out_channel_layout = AV_CH_LAYOUT_STEREO_DOWNMIX;
                                out_channels = 2;
                            }

                            av_opt_set_int(swr, "in_channel_layout",    c->channel_layout,	0);
                            av_opt_set_int(swr, "out_channel_layout",   out_channel_layout,	0);
#endif
                            av_opt_set_int(swr, "in_sample_rate",		c->sample_rate,		0);
                            av_opt_set_int(swr, "out_sample_rate",		out_sample_rate,	0);
                            av_opt_set_int(swr, "in_sample_fmt",		c->sample_fmt,		0);
                            av_opt_set_int(swr, "out_sample_fmt",		AV_SAMPLE_FMT_S16,	0);
        

                            e = swr_init(swr);
                            if (e < 0) 
                            {
#if HAVE_CH_LAYOUT
                                char icl[128];
                                char ocl[128];
                                av_channel_layout_describe(&c->ch_layout, icl, sizeof(icl-1));
                                av_channel_layout_describe(&out_channel_layout, ocl, sizeof(ocl-1));
                                ffmpeg_err("swr_init: %d (icl=%s ocl=%s isr=%d osr=%d isf=%d osf=%d\n",
                                    -e, icl, ocl, c->sample_rate, out_sample_rate, c->sample_fmt, AV_SAMPLE_FMT_S16);
#else
                                ffmpeg_err("swr_init: %d (icl=%d ocl=%d isr=%d osr=%d isf=%d osf=%d\n",
                                    -e, (int32_t)c->channel_layout, (int32_t)out_channel_layout, c->sample_rate, out_sample_rate, c->sample_fmt, AV_SAMPLE_FMT_S16);
#endif
                                swr_free(&swr);
                                swr = NULL;
                            }
                        }
                        
                        uint8_t *output[8] = {NULL};
                        int32_t in_samples = decoded_frame->nb_samples;
                        int32_t out_samples = av_rescale_rnd(swr_get_delay(swr, c->sample_rate) + in_samples, out_sample_rate, c->sample_rate, AV_ROUND_UP);
                        e = av_samples_alloc(&output[0], NULL, out_channels, out_samples, AV_SAMPLE_FMT_S16, 1);
                        if (e < 0) 
                        {
                            ffmpeg_err("av_samples_alloc: %d\n", -e);
                            continue;
                        }
                        int64_t next_in_pts = av_rescale(wrapped_frame_get_best_effort_timestamp(decoded_frame),
                                         pktStream->time_base.num * (int64_t)out_sample_rate * c->sample_rate,
                                         pktStream->time_base.den);
                        int64_t next_out_pts = av_rescale(swr_next_pts(swr, next_in_pts),
                                         pktStream->time_base.den,
                                         pktStream->time_base.num * (int64_t)out_sample_rate * c->sample_rate);

                        currentAudioPts = audioTrack->pts = pts = resolveAndCachePtsOffset(
                                audioPtsOffsetCache, PTS_OFFSET_CACHE_SIZE, (void*)pktStream,
                                calcPts(pktStream, next_out_pts),
                                &lastGoodAudioPts, &audioCacheNextSlot, "AUDIO",
                                1, lastGoodVideoPts, packetCounterAtLastGoodVideoPts,
                                lastGoodVideoPtsMonoUs,
                                lastGoodVideoPtsTrusted,
                                totalPacketCounter, &packetCounterAtLastGoodAudioPts,
                                &lastGoodAudioPtsWallClock,
                                &lastGoodAudioPtsMonoUs,
                                &lastGoodAudioPtsTrusted,
                                &sessionBasePts,
                                use_custom_io[cAVIdx] != 0,
                                &audioJustSeeked);
                        if (currentAudioPts != INVALID_PTS_VALUE) ls_set_pts(&ls_last_a, currentAudioPts);
                        out_samples = swr_convert(swr, &output[0], out_samples, (const uint8_t **) decoded_frame->extended_data, in_samples);
                        if (out_samples > 0 && 2 == out_channels)
                        {
                            pcm_select_channel((int16_t *)output[0], out_samples, pcm_audio_channel);
                        }
                        
                        //////////////////////////////////////////////////////////////////////
                        // Update pcmExtradata according to decode parameters
#if HAVE_CH_LAYOUT
                        pcmExtradata.channels              = out_channel_layout.nb_channels;
#else
                        pcmExtradata.channels              = av_get_channel_layout_nb_channels(out_channel_layout);
#endif
                        pcmExtradata.bits_per_coded_sample = 16;
                        pcmExtradata.sample_rate           = out_sample_rate;
                        /* In diesem Softwaredecode-Zweig wurde bResampling bisher nie
                         * gesetzt (nur der Raw-PCM-Passthrough-Zweig oben tut das) -
                         * pcm.c sah dadurch einen undefinierten Stack-Wert statt des
                         * tatsaechlichen restart_audio_resampling-Zustands. */
                        pcmExtradata.bResampling           = restart_audio_resampling;
                        // The data described by the sample format is always in native-endian order
#ifdef WORDS_BIGENDIAN
                        pcmExtradata.codec_id       = AV_CODEC_ID_PCM_S16BE;
#else
                        pcmExtradata.codec_id       = AV_CODEC_ID_PCM_S16LE;
#endif

                        //////////////////////////////////////////////////////////////////////

                        avOut.data       = output[0];
                        avOut.len        = out_samples * sizeof(int16_t) * out_channels;

                        avOut.pts        = pts;
                        avOut.extradata  = (unsigned char *) &pcmExtradata;
                        avOut.extralen   = sizeof(pcmExtradata);
                        avOut.frameRate  = 0;
                        avOut.timeScale  = 0;
                        avOut.width      = 0;
                        avOut.height     = 0;
                        avOut.type       = "audio";

                        if (!context->playback->BackWard && Write(context->output->audio->Write, context, &avOut, pts, packetStamp) < 0)
                        {
                            ffmpeg_err("writing data to audio device failed\n");
                        }
                        else
                        {
                            /* Erst jetzt, nach einem tatsaechlich erfolgreich
                             * geschriebenen Frame, das Reinit-Flag loeschen (siehe
                             * Kommentar oben am Schleifenanfang). */
                            restart_audio_resampling = 0;
                        }
                        pcm_audio_export_write((const uint8_t *) output[0], (uint32_t) avOut.len,
                                               (uint32_t) pcmExtradata.sample_rate, (uint16_t) pcmExtradata.channels);
                        av_freep(&output[0]);
                    }
                }
                else if (audioTrack->have_aacheader == 1)
                {
                    ffmpeg_printf(200, "write audio aac\n");
                    ffmpeg_printf(200, "> %hhx %hhx %hhx %hhx %x %hhx %hhx\n", packet.data[0], packet.data[1], packet.data[2], packet.data[3], packet.data[4], packet.data[5], packet.data[6]);

                    avOut.data       = packet.data;
                    avOut.len        = packet.size;
                    avOut.pts        = pts;
                    avOut.extradata  = audioTrack->aacbuf;
                    avOut.extralen   = audioTrack->aacbuflen;
                    avOut.frameRate  = 0;
                    avOut.timeScale  = 0;
                    avOut.width      = 0;
                    avOut.height     = 0;
                    avOut.type       = "audio";

                    if (!context->playback->BackWard && Write(context->output->audio->Write, context, &avOut, pts, packetStamp) < 0)
                    {
                        ffmpeg_err("(aac) writing data to audio device failed\n");
                    }
                }
                else if (pcmExtradata.codec_id == AV_CODEC_ID_VORBIS || pcmExtradata.codec_id == AV_CODEC_ID_OPUS ||
                         pcmExtradata.codec_id == AV_CODEC_ID_WMAV1 || pcmExtradata.codec_id == AV_CODEC_ID_WMAV2 ||
                         pcmExtradata.codec_id == AV_CODEC_ID_WMAPRO || pcmExtradata.codec_id == AV_CODEC_ID_WMALOSSLESS) {
                    avOut.data       = packet.data;
                    avOut.len        = packet.size;
                    avOut.pts        = pts;
                    avOut.extradata  = (uint8_t *) &pcmExtradata;
                    avOut.extralen   = sizeof(pcmExtradata);
                    avOut.frameRate  = 0;
                    avOut.timeScale  = 0;
                    avOut.width      = 0;
                    avOut.height     = 0;
                    avOut.type       = "audio";

                    pcmExtradata.private_data = pAudioExtradata;
                    pcmExtradata.private_size = audioExtradataSize;

                    if (!context->playback->BackWard && Write(context->output->audio->Write, context, &avOut, pts, packetStamp) < 0) {
                        ffmpeg_err("writing data to audio device failed\n");
                    }
                }
                else
                {
                    avOut.data       = packet.data;
                    avOut.len        = packet.size;
                    avOut.pts        = pts;
                    avOut.extradata  = pAudioExtradata;
                    avOut.extralen   = audioExtradataSize;
                    avOut.frameRate  = 0;
                    avOut.timeScale  = 0;
                    avOut.width      = 0;
                    avOut.height     = 0;
                    avOut.type       = "audio";

                    if (!context->playback->BackWard && Write(context->output->audio->Write, context, &avOut, pts, packetStamp) < 0)
                    {
                        ffmpeg_err("writing data to audio device failed\n");
                    }
                }
            }
            else if (subtitleTrack && (subtitleTrack->Id == pid))
            {
                int64_t duration = -1;
                int64_t pts = calcPts(subtitleTrack->stream, packet.pts);
                AVStream *stream = subtitleTrack->stream;
                
                if (packet.duration != 0)
                {
                    // duration in milliseconds
                    duration = (int64_t)av_rescale(packet.duration, (int64_t)stream->time_base.num * 1000, stream->time_base.den); 
                }
                else if(get_packet_duration(&packet) != 0 && get_packet_duration(&packet) != AV_NOPTS_VALUE )
                {
                    // duration in milliseconds
                    duration = (int64_t)av_rescale(get_packet_duration(&packet), (int64_t)stream->time_base.num * 1000, stream->time_base.den); 
                }

                /* fake_last_subtitle haengt am WebVTT-Ende einen leeren Cue ohne
                 * gueltigen PTS (INVALID_PTS_VALUE) an: nicht senden (skyjet18 7c7b82d) */
                if ((duration > 0 || duration == -1) && pts != INVALID_PTS_VALUE)
                {
                    SubtitleOut_t subOut;
                    memset(&subOut, 0, sizeof(subOut));
                    subOut.trackId = pid;
                    subOut.data = (uint8_t *)packet.data;
                    subOut.len = packet.size;
                    subOut.pts = pts;
                    subOut.durationMS = duration;
                    subOut.extradata = get_codecpar(stream)->extradata;
                    subOut.extralen  = get_codecpar(stream)->extradata_size;
                    subOut.width     = get_codecpar(stream)->width;;
                    subOut.height    = get_codecpar(stream)->height;;
                    if (Write(context->output->subtitle->Write, context, &subOut, pts, packetStamp) < 0)
                    {
                        ffmpeg_err("writing data to teletext fifo failed\n");
                    }
                }
            }
            else
            {
                /* Weder Video- noch Audio- noch Untertitel-Branch hat das Paket
                 * genommen. Fuer echte Timed-Metadata/ID3-Pakete ist das normal
                 * und wird nicht geloggt. Wenn das Paket laut Demuxer aber
                 * TATSAECHLICH Video oder Audio ist, ist das ein Problem: entweder
                 * der Typ-Guard von heute hat es bei einer Id-Kollision abgelehnt
                 * (frueher waere es fehlgeroutet worden), oder videoTrack->Id/
                 * audioTrack->Id wurden nach einem Stream-Wechsel nie aufgefrischt.
                 * Beides kann dazu fuehren, dass ein Track fuer den Rest der
                 * Session gar nicht mehr beschrieben wird (Standbild). */
                int32_t realType = get_codecpar(avContextTab[cAVIdx]->streams[packet.stream_index])->codec_type;
                if (g_verbose_logging && (realType == AVMEDIA_TYPE_VIDEO || realType == AVMEDIA_TYPE_AUDIO))
                {
                    FILE *dlog = fopen("/tmp/exteplayer3_dropped_packet.log", "a");
                    if (dlog)
                    {
                        fprintf(dlog, "%ld DROPPED pid=%d videoTrackId=%d audioTrackId=%d realCodecType=%d pktSize=%d\n",
                                (long)time(NULL), pid,
                                videoTrack ? videoTrack->Id : -1,
                                audioTrack ? audioTrack->Id : -1,
                                realType, packet.size);
                        fclose(dlog);
                    }
                }
            }
        }
        else
        {
#ifdef HAVE_KEYFRAME_TRICK
            if (trickSpeed && ffmpegStatus < 0 && ffmpegStatus != AVERROR_EXIT && !PlaybackDieNow(0))
            {
                /* the end of the input while winding: the last picture
                 * stays, as when no keyframe is beyond it; c plays on */
                if (trickDueUs != INT64_MAX)
                {
                    ffmpeg_printf(10, "trick: end of the input after %"PRId64"\n", trickKeyPts);
                    trickDueUs = INT64_MAX;
                    E2iSendMsg("{\"PLAYBACK_TRICK_END\":{\"dir\":%d}}\n", trickSpeed > 0 ? 1 : -1);
                }
                trickStep = true;
                releaseMutex(__FILE__, __FUNCTION__,__LINE__);
                usleep(10000);
                continue;
            }
#endif
            if( 0 != ffmpegStatus )
            {
                static char errbuf[256];

                if (ffmpegStatus == AVERROR_EOF)
                {
                    isEOFReached[cAVIdx] = 1;
                }

                if( 0 == av_strerror(ffmpegStatus, errbuf, sizeof(errbuf)) )
                {
                    /* In this way we inform user about error within the core
                     */
                    printf("{\"log\":\"Frame read error: '%s'\"}\n", errbuf);
                }
                
                /*
                if( ffmpegStatus == AVERROR(EAGAIN) )
                {
                    continue;
                }
                */
                ffmpegStatus = 0;
            }
            
            if(!is_finish_timeout(cAVIdx) && !context->playback->isTSLiveMode)
            {
                isWaitingForFinish = 1;
                update_finish_timeout(cAVIdx);
                releaseMutex(__FILE__, __FUNCTION__,__LINE__);
                usleep(100000);
                continue;
            }
            else
            {
                uint8_t bEndProcess = 1;
                if (context->playback->isTSLiveMode)
                {
                    seek_target_bytes = 0;
                    do_seek_target_bytes = true;
                    bEndProcess = 0;
                }
                else if( 1 == context->playback->isLoopMode )
                {
                    int64_t tmpLength = 0;
                    if( 0 == container_ffmpeg_get_length(context, &tmpLength) && tmpLength > 0 && get_play_pts() > 0)
                    {
                        seek_target_seconds = 0;
                        do_seek_target_seconds = 1;

                        bEndProcess = 0;
                        context->output->Command(context, OUTPUT_CLEAR, NULL);
                        context->output->Command(context, OUTPUT_PLAY, NULL);
                        printf("{\"log\":\"Loop mode: jump to the start.\"}\n");
                    }
                }
                
                // av_read_frame failed
                ffmpeg_err("no data ->end of file reached ? \n");
                wrapped_packet_unref(&packet);
                releaseMutex(__FILE__, __FUNCTION__,__LINE__);
                if( bEndProcess )
                {
                    break; // while
                }
                else
                {
                    continue;
                }
            }
        }
        wrapped_packet_unref(&packet);
        releaseMutex(__FILE__, __FUNCTION__,__LINE__);
    } /* while */

    if (swr)
    {
        swr_free(&swr);
    }
    
    if (decoded_frame)
    {
        wrapped_frame_free(&decoded_frame);
    }
    AudioTranscoderClose(&audioTranscoder);
    
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(56, 34, 100)
    mpeg4p2_context_close(mpeg4p2_context);
#endif
#ifdef HAVE_FLV2MPEG4_CONVERTER
    flv2mpeg4_context_close(&flv2mpeg4_context);
#endif

    /* isPlaying und dieNow VOR dem Join setzen: ls_thread wartet in seiner
     * eigenen Warteschleife (siehe ls_thread() oben) genau auf isPlaying==0.
     * Die obige Hauptschleife kann aber auch per EOF/break verlassen werden,
     * ohne dass isPlaying vorher auf 0 gesetzt wurde (das passiert sonst nur
     * in container_ffmpeg_stop()) - ohne diese Reihenfolge wuerde der Join
     * unten dann auf immer blockieren. Erst nach dem Join hasPlayThreadStarted freigeben, damit
     * container_ffmpeg_stop() main()s free(g_player) nicht zulaesst, waehrend
     * ls_thread noch auf context->playback zugreifen koennte
     * (Use-After-Free). */
    context->playback->isPlaying = 0;
    PlaybackDieNow(1);
    if (ls_tid_valid)
    {
        pthread_join(ls_tid, NULL);
        ls_tid_valid = 0;
    }

    PlayThreadSetRunning(0);
    ffmpeg_printf(10, "terminating\n");
}

/* **************************** */
/* Container part for ffmpeg    */
/* **************************** */

static int32_t terminating = 0;

static int32_t interrupt_cb(void *ctx)
{
    PlaybackHandler_t *p = (PlaybackHandler_t *)ctx;
    return p->abortRequested || PlaybackDieNow(0);
}

#ifdef USE_CUSTOM_IO
typedef struct CustomIOCtx_t 
{ 
    FILE *pFile;
    FILE *pMoovFile;
    int64_t iOffset;
    
    char *szFile;
    uint64_t iFileSize;
    char *szMoovAtomFile;
    uint64_t iMoovAtomOffset;
} CustomIOCtx_t;

CustomIOCtx_t* custom_io_tab[IPTV_AV_CONTEXT_MAX_NUM] = {NULL, NULL};

int SAM_ReadFunc(void *ptr, uint8_t *buffer, int lSize)
{
    CustomIOCtx_t *io = (CustomIOCtx_t *)ptr;
    int ret = 0;
    
    if (!io->pMoovFile)
    {
        ret = (int)fread( (void *) buffer, (size_t) 1, (size_t) lSize, io->pFile );
        if (ret == 0)
        {
            if (feof(io->pFile))
                return AVERROR_EOF;
            if (ferror(io->pFile))
                return AVERROR(errno ? errno : EIO);
        }
    }
    else
    {
        if (io->iOffset < io->iMoovAtomOffset)
        {
            ret = (int)fread( (void *) buffer, (size_t) 1, (size_t) lSize, io->pFile );
            buffer += ret;
            lSize -= ret;
        }

        if (io->iOffset + ret >= io->iMoovAtomOffset)
        {
            if (ret)
            {
                if (fseeko(io->pMoovFile, io->iOffset + ret - io->iMoovAtomOffset, SEEK_SET))
                {
                    // something goes wrong
                    ffmpeg_err("fseeko on moov atom file fail \n");
                    lSize = 0;
                }
            }

            ret += (int)fread( (void *) buffer, (size_t) 1, (size_t) lSize, io->pMoovFile );
        }

        io->iOffset += ret;
        if (ret == 0)
        {
            return AVERROR_EOF;
        }
    }
    return ret;
}

// whence: SEEK_SET, SEEK_CUR, SEEK_END (like fseek) and AVSEEK_SIZE
int64_t SAM_SeekFunc(void *ptr, int64_t pos, int whence)
{   
    CustomIOCtx_t *io = (CustomIOCtx_t *)ptr;
    int64_t ret = -1;
    if (!io->pMoovFile)
    {
        if( AVSEEK_SIZE == whence )
        {
            /* Kein fstat()/struct stat hier: auf VTi15 (glibc 2.30, ARM) liefert
             * der time64-fstat-Wrapper (glibc_compat.c) st_size zuverlaessig 0
             * (Kernel-struct-stat64-Layout vs. Host-Compiler-Erwartung passen
             * nicht zusammen), FFmpeg haelt die Datei dann fuer laengenlos und
             * "Springen" bricht die Wiedergabe ab (PLAYBACK_LENGTH:0). fseeko/
             * ftello werden im else-Zweig bereits unten fuer alle anderen Seeks
             * verwendet und funktionieren nachweislich korrekt auf allen
             * Plattformen - hier nur zusaetzlich ans Dateiende und zurueck. */
            off_t curr = ftello(io->pFile);
            if (fseeko(io->pFile, 0, SEEK_END) == 0)
            {
                ret = (int64_t)ftello(io->pFile);
                fseeko(io->pFile, curr, SEEK_SET);
            }
        }
        else
        {
            ret = (int64_t)fseeko(io->pFile, (off_t)pos, whence);
            if(0 == ret)
            {
                ret = (int64_t)ftello(io->pFile);
            }
        }
    }
    else
    {
        switch(whence)
        {
            case SEEK_SET:
                ret = pos;
                break;
            case SEEK_CUR:
                ret += pos;
                break;
            case SEEK_END:
                ret = io->iFileSize + pos;
                break;
            case AVSEEK_SIZE:
                return io->iFileSize;
            default:
                return -1;
        }
        
        if (ret >= 0 && ret <= io->iFileSize)
        {
            if (ret < io->iMoovAtomOffset)
            {
                if(!fseeko(io->pFile, (off_t)ret, SEEK_SET))
                    io->iOffset = ret;
                else
                    ret = -1;
            }
            else
            {
                if(!fseeko(io->pMoovFile, (off_t)(ret - io->iMoovAtomOffset), SEEK_SET))
                    io->iOffset = ret;
                else
                    ret = -1;
            }
        }
        else
        {
            ret = -1;
        }
    }
    return ret;
}

AVIOContext* container_ffmpeg_get_avio_context(CustomIOCtx_t *custom_io, size_t avio_ctx_buffer_size)
{
    if(strstr(custom_io->szFile, "file://") == custom_io->szFile)
        custom_io->szFile += 7;
    
    custom_io->pFile = fopen(custom_io->szFile, "rb");
    if(NULL == custom_io->pFile)
    {
        return NULL;
    }
    
    if (custom_io->szMoovAtomFile && custom_io->szMoovAtomFile[0] != '\0')
    {
        if(strstr(custom_io->szMoovAtomFile, "file://") == custom_io->szMoovAtomFile)
            custom_io->szMoovAtomFile += 7;
        
        custom_io->pMoovFile = fopen(custom_io->szMoovAtomFile, "rb");
        if(NULL == custom_io->pMoovFile)
        {
            fclose(custom_io->pFile);
            return NULL;
        }
    }
    
    AVIOContext *avio_ctx = NULL;
    uint8_t *avio_ctx_buffer = NULL;
    
    avio_ctx_buffer = av_malloc(avio_ctx_buffer_size);
    if (!avio_ctx_buffer) 
    {
        return NULL;
    }
    avio_ctx = avio_alloc_context(avio_ctx_buffer, avio_ctx_buffer_size, 0, custom_io, &SAM_ReadFunc, NULL, &SAM_SeekFunc);
    if (!avio_ctx) 
    {
        return NULL;
    }
    return avio_ctx;
}
#endif

/* MPEG-TS stream_type 0x11 ist AAC in LATM (ISO/IEC 13818-1), FFmpeg
 * ueberlaesst den Codec dem LOAS-Demuxer-Probe. Bei der kurzen Analyse eines
 * Live-Streams kann der Probe so einer Spur erst bei der letzten Flush von
 * avformat_find_stream_info() enden (ein PES-Paket, Score 25): der geprobte
 * Codec geht auf den Stream und wird danach vom nicht aktualisierten
 * Codec-Context ueberschrieben, codec none, type unknown, dauerhaft. Die
 * Spur wird nicht angelegt, der Demuxer reicht ganze PES-Pakete davon durch
 * (z.B. DVB-T2 ueber Tvheadend, Hauptton verloren). Mit gesetztem Codec
 * splittet FFmpegs Parser das PES wie bei jeder LATM-Spur in LOAS-Frames. */
static void mpegts_latm_codec_fix(AVFormatContext *avContext)
{
    uint32_t i;
    if (!avContext || !avContext->iformat || strcmp(avContext->iformat->name, "mpegts"))
        return;
    for (i = 0; i < avContext->nb_streams; i++)
    {
        AVStream *stream = avContext->streams[i];
        AVCodecParameters *par = get_codecpar(stream);
        if (par->codec_id == AV_CODEC_ID_NONE && par->codec_tag == 0x11 &&
            (par->codec_type == AVMEDIA_TYPE_UNKNOWN || par->codec_type == AVMEDIA_TYPE_DATA ||
             par->codec_type == AVMEDIA_TYPE_AUDIO))
        {
            par->codec_type = AVMEDIA_TYPE_AUDIO;
            par->codec_id = AV_CODEC_ID_AAC_LATM;
            ffmpeg_printf(1, "stream %d (pid 0x%x): MPEG-TS type 0x11 ohne Codec nach dem Probe, auf AAC LATM gesetzt\n",
                          stream->index, stream->id);
        }
    }
}

/* Manche CDN-Edges antworten ab und zu mit einem 5xx oder einer Fehlerseite
 * unter Erfolgsstatus: der Probe schlaegt dann mit AVERROR_INVALIDDATA fehl
 * und die Wiedergabe startet nicht, obwohl die naechste Anfrage klappen
 * wuerde. Ein http(s)-Open das so fehlschlaegt wird wiederholt (siehe
 * open_input_retrying() unten), alles andere (404, 403, andere Protokolle)
 * bekommt weiter nur einen Versuch. Uebernommen aus skyjet18/exteplayer3
 * 62b55cc+cb5ee14 (urspruenglich TangoCash/ni-libstb-hal). */
#define OPEN_HTTP_ATTEMPTS        3
#define OPEN_HTTP_RETRY_PAUSE_MS  500
#define OPEN_HTTP_RETRY_WINDOW_MS 10000

static int open_err_transient(int err)
{
    return err == AVERROR_INVALIDDATA ||
           err == AVERROR_HTTP_SERVER_ERROR ||
           err == AVERROR(EAGAIN) ||
           err == AVERROR(ETIMEDOUT) ||
           err == AVERROR(ECONNRESET) ||
           err == AVERROR_EOF;
}

/* q (abortRequested) oder Wiedergabeende */
static int open_stop_requested(PlaybackHandler_t *p)
{
    return p->abortRequested || PlaybackDieNow(0);
}

/* Pause vor dem naechsten Versuch, durch einen Stop beendbar; 1: weiter */
static int open_retry_pause(PlaybackHandler_t *p, uint32_t ms)
{
    while (ms)
    {
        uint32_t step = ms < 20 ? ms : 20;
        if (open_stop_requested(p))
            return 0;
        usleep(step * 1000);
        ms -= step;
    }
    return !open_stop_requested(p);
}

/* Warum der Interrupt-Callback ein Open beendet hat (AVERROR_EXIT): einmal
 * am Ende des Opens geloggt, nicht aus dem Callback selbst (der wird von
 * FFmpeg in engen Schleifen abgefragt). */
static void open_log_interrupted(PlaybackHandler_t *p, int err)
{
    if (err != AVERROR_EXIT)
        return;
    ffmpeg_printf(10, "open interrupted: abortRequested=%u dieNow=%d\n",
                  (unsigned)p->abortRequested, (int)PlaybackDieNow(0));
}

/* avformat_open_input() mit Wiederholung bei transientem http(s)-Fehler
 * (siehe open_err_transient()). Ein fehlgeschlagenes Open hat den Context
 * schon freigegeben und die verwendeten Optionen aus dem Dictionary
 * entnommen: jeder neue Versuch bekommt einen frischen Context mit
 * Interrupt-Callback und eine Kopie der Optionen wie zuvor. Ein Stop
 * waehrend eines Versuchs oder der Pause beendet sofort (AVERROR_EXIT). */
static int open_input_retrying(Context_t *context, int32_t AVIdx, const char *filename,
                               AVInputFormat *fmt, AVDictionary **opts)
{
    PlaybackHandler_t *p = context->playback;
    AVDictionary *saved = NULL;
    /* Schema http: oder https: (nur dafuer gilt die Wiederholung) */
    int http = !strncmp(filename, "http", 4) &&
               (filename[4] == ':' || (filename[4] == 's' && filename[5] == ':'));
    uint32_t window = p->httpTimeout > OPEN_HTTP_RETRY_WINDOW_MS ? p->httpTimeout : OPEN_HTTP_RETRY_WINDOW_MS;
    int64_t start = av_gettime_relative();
    int attempt, err;
    int lateRetry = 0;

    if (http && av_dict_copy(&saved, *opts, 0) < 0)
    {
        av_dict_free(&saved);
        http = 0;
    }
    for (attempt = 1; ; attempt++)
    {
        err = avformat_open_input(&avContextTab[AVIdx], filename, fmt, opts);
        if (!err || !http || attempt >= OPEN_HTTP_ATTEMPTS || !open_err_transient(err))
            break;
        if ((av_gettime_relative() - start) / 1000 >= (int64_t)window)
        {
            /* Ein Zusatzversuch nach ETIMEDOUT fuer traege IPTV-Server, die
             * erst die zweite Anfrage bedienen (skyjet18 15fb1c1). */
            if (err == AVERROR(ETIMEDOUT) && !lateRetry)
            {
                lateRetry = 1;
            }
            else
            {
                ffmpeg_err("open failed %d after %u s, not tried again: %s\n",
                           err, (unsigned)((av_gettime_relative() - start) / AV_TIME_BASE), filename);
                break;
            }
        }
        ffmpeg_err("open failed %d (attempt %d of %d), trying again: %s\n",
                   err, attempt, OPEN_HTTP_ATTEMPTS, filename);
        if (!open_retry_pause(p, OPEN_HTTP_RETRY_PAUSE_MS * attempt))
        {
            err = AVERROR_EXIT;
            break;
        }
        avContextTab[AVIdx] = avformat_alloc_context();
        if (!avContextTab[AVIdx])
        {
            err = AVERROR(ENOMEM);
            break;
        }
        avContextTab[AVIdx]->interrupt_callback.callback = interrupt_cb;
        avContextTab[AVIdx]->interrupt_callback.opaque = p;
        av_dict_free(opts);
        if (av_dict_copy(opts, saved, 0) < 0)
        {
            avformat_free_context(avContextTab[AVIdx]);
            avContextTab[AVIdx] = NULL;
            err = AVERROR(ENOMEM);
            break;
        }
    }
    av_dict_free(&saved);
    return err;
}

int32_t container_ffmpeg_init_av_context(Context_t *context, char *filename, uint64_t fileSize, char *moovAtomFile, uint64_t moovAtomOffset, int32_t AVIdx)
{
    int32_t err = 0;
    AVInputFormat *fmt = NULL;
    if (AVIdx >= 0 && AVIdx < 2)
    {
        isEOFReached[AVIdx] = 0; // Reset EOF flag on start
    }
    avContextTab[AVIdx] = avformat_alloc_context();
    avContextTab[AVIdx]->interrupt_callback.callback = interrupt_cb;
    avContextTab[AVIdx]->interrupt_callback.opaque = context->playback;

#ifdef USE_CUSTOM_IO
    if(0 == strstr(filename, "://") || 
       0 == strncmp(filename, "file://", 7))
    {
        AVIOContext *avio_ctx = NULL;
        custom_io_tab[AVIdx] = malloc(sizeof(CustomIOCtx_t));
        memset(custom_io_tab[AVIdx], 0x00, sizeof(CustomIOCtx_t));
        
        custom_io_tab[AVIdx]->szFile = filename;
        custom_io_tab[AVIdx]->iFileSize = fileSize;
        custom_io_tab[AVIdx]->szMoovAtomFile = moovAtomFile;
        custom_io_tab[AVIdx]->iMoovAtomOffset = moovAtomOffset;
        
        avio_ctx = container_ffmpeg_get_avio_context(custom_io_tab[AVIdx], 4096);
        if(avio_ctx)
        {
            avContextTab[AVIdx]->pb = avio_ctx;
            use_custom_io[AVIdx] = 1;
        }
        else
        {
            free(custom_io_tab[AVIdx]);
            custom_io_tab[AVIdx] = NULL;
            return cERR_CONTAINER_FFMPEG_OPEN;
        }
    }
#endif

    AVDictionary *avio_opts = NULL;
    AVDictionary **pavio_opts = NULL;
    av_dict_copy(&avio_opts, g_avio_opts, 0);

    eRTMPProtoImplType rtmpProtoImplType = RTMP_NONE;
    uint8_t numOfRTMPImpl = 0;
    if (0 == strncmp(filename, "ffrtmp", 6))
    {
        filename = filename + 2;
        rtmpProtoImplType = RTMP_NATIVE;
    }
    
    if (1 == rtmp_proto_impl)
    {
        rtmpProtoImplType = RTMP_NATIVE;
    } 
    else if (2 == rtmp_proto_impl)
    {
        rtmpProtoImplType = RTMP_LIBRTMP;
    }

    if (0 == strncmp(filename, "rtmp://", 7) ||
        0 == strncmp(filename, "rtmpe://", 8) ||
        0 == strncmp(filename, "rtmps://", 8) ||
        0 == strncmp(filename, "rtmpt://", 8) ||
        0 == strncmp(filename, "rtmpte://", 9) ||
        0 == strncmp(filename, "rtmpts://", 9))
    {
        /* At first we need to check which protocol 
         * implementations we have
         */
        void *opaque = NULL;
        const char *protoName = NULL;
        uint8_t haveNativeProto = 0;
        
        while (protoName = avio_enum_protocols(&opaque, 1))
        {
            if (0 == strcmp("rtmp", protoName))
            {
                ++numOfRTMPImpl;
            }
            else if (0 == strcmp("ffrtmp", protoName))
            {
                // ffmpeg has patch to have both native and librtmp implementations
                ++numOfRTMPImpl;
                haveNativeProto = 2;
            }
            else if (0 == strncmp("rtmpts", protoName, 6))
            {
                // rtmpts is only available in native implementation
                // rtmpts is listed after rtmp
                haveNativeProto = 1;
            }
        }
        
        if (haveNativeProto > 0)
        {
            if (numOfRTMPImpl > 1) // we have both
            {
                if (rtmpProtoImplType == RTMP_NONE)
                {
                    /* if we have both impl, we will prefer native
                     * unless uri contain param wich can be understandable
                     * only by librtmp
                     */
                    if (strstr(filename, " token=") || 
                        strstr(filename, " jtv="))
                    {
                        rtmpProtoImplType = RTMP_LIBRTMP;
                    }
                    else
                    {
                        rtmpProtoImplType = RTMP_NATIVE;
                    }
                }
            }
            else
            {
                rtmpProtoImplType = RTMP_NATIVE;
            }
        }
        else
        {
            rtmpProtoImplType = RTMP_LIBRTMP;
        }
        
        if (RTMP_NATIVE == rtmpProtoImplType)
        {
            char *baseUri = strdup(filename);
            char *token  = NULL;
            char *tokenPos = NULL;

            // check if uri have additional params
            if ((token = strtok_r(baseUri, " ", &tokenPos)) != NULL )
            {
                /* every value comes from the uri behind its first space: the
                 * whole uri with its terminating NUL holds each of them, and
                 * all conn values with the spaces between them */
                size_t paramSize = strlen(filename) + 1;
                char *conn = malloc(paramSize);
                char *swfUrl = malloc(paramSize);
                char *swfVfy = malloc(paramSize);
                char *poseq, *key, *value;
                if (!conn || !swfUrl || !swfVfy)
                {
                    ffmpeg_err("cannot allocate the rtmp parameters\n");
                    free(conn);
                    free(swfUrl);
                    free(swfVfy);
                    free(baseUri);
                    av_dict_free(&avio_opts);
                    avformat_free_context(avContextTab[AVIdx]);
                    avContextTab[AVIdx] = NULL;
                    return cERR_CONTAINER_FFMPEG_NOMEM;
                }
                conn[0] = '\0';
                swfUrl[0] = '\0';
                swfVfy[0] = '\0';
                token = NULL;
                while((token = strtok_r(token, " ", &tokenPos)) != NULL)
                {
                    if ((poseq = strchr(token, '=')) != NULL)
                    {
                        *poseq = '\0';
                        key = token;
                        value = poseq + 1;
                        ffmpeg_printf(20, "rtmp_key = \"%s\", rtmp_value = \"%s\"\n", key, value);
                        /* translate librtmp connection parameters to ffmpeg ones routin provided by @mx3L
                         *
                         * librtmp parameters     - https://rtmpdump.mplayerhq.hu/librtmp.3.html
                         * ffmpeg rtmp parameters - https://ffmpeg.org/ffmpeg-protocols.html#rtmp
                         */
                        if (!strcasecmp(key, "app"))
                        {
                            av_dict_set(&avio_opts, "rtmp_app", value, 0);
                        }
                        else if (!strcasecmp(key, "conn"))
                        {
                            if (conn[0] != '\0')
                            {
                                strcat(conn, " ");
                            }
                            strcat(conn, value);
                        }
                        else if (!strcasecmp(key, "buffer"))
                        {
                            av_dict_set(&avio_opts, "rtmp_buffer", value, 0);
                        }
                        else if (!strcasecmp(key, "flashVer"))
                        {
                            av_dict_set(&avio_opts, "rtmp_flashver", value, 0);
                        }
                        else if (!strcasecmp(key, "live"))
                        {
                            av_dict_set(&avio_opts, "rtmp_live", value, 0);
                        }
                        else if (!strcasecmp(key, "pageUrl"))
                        {
                            av_dict_set(&avio_opts, "rtmp_pageurl", value, 0);
                        }
                        else if (!strcasecmp(key, "playpath"))
                        {
                            av_dict_set(&avio_opts, "rtmp_playpath", value, 0);
                        }
                        else if (!strcasecmp(key, "subscribe"))
                        {
                            av_dict_set(&avio_opts, "rtmp_subscribe", value, 0);
                        }
                        else if (!strcasecmp(key, "swfUrl"))
                        {
                            strcpy(swfUrl, value);
                        }
                        // ffmpeg expects this value to contain url to player swf
                        // not a 1|0|TRUE like librtmp
                        else if (!strcasecmp(key, "swfVfy"))
                        {
                            strcpy(swfVfy, value);
                        }
                        else if (!strcasecmp(key, "tcUrl"))
                        {
                            av_dict_set(&avio_opts, "rtmp_tcurl", value, 0);
                        }
                        // timeout is ment for incoming connections
                        else if (!strcasecmp(key, "timeout"))
                        {
                        }
                        else
                        {
                            // threat as direct options
                            // for example rtmp_swfhash, rtmp_swfsize
                            av_dict_set(&avio_opts, key, value, 0);
                        }
                    }
                    token = NULL;
                }
                
                if (conn[0] != '\0')
                {
                    av_dict_set(&avio_opts, "rtmp_conn", conn, 0);
                }
                free(conn);

                if (swfUrl[0] != '\0')
                {
                    if (swfVfy[0] == '1' || !strncasecmp(swfVfy, "true", 4))
                    {
                        av_dict_set(&avio_opts, "rtmp_swfverify", swfUrl, 0);
                    }
                    else
                    {
                        av_dict_set(&avio_opts, "rtmp_swfurl", swfUrl, 0);
                    }
                }
                free(swfUrl);
                free(swfVfy);
            }
            
            if (2 == haveNativeProto)
            {
                filename = malloc(strlen(baseUri) + 2 + 1);
                strncpy(filename, "ff", 2);
                strcpy(filename+2, baseUri);
                free(baseUri);
                // memory leak, only once, so does not matter
            }
            else
            {
                filename = baseUri;
                // memory leak, only once, so does not matter
            }
        }
    }
    else if(0 == strncmp(filename, "http://", 7) || 
            0 == strncmp(filename, "https://", 8))
    {
    	char num[16];

    	snprintf( num, sizeof(num), "%u000", context->playback->httpTimeout );
        av_dict_set(&avio_opts, "timeout", num, 0); // default is 10s
        /* "timeout" (oben) wirkt nur auf die initial per avformat_open_input()
         * geoeffnete Verbindung -- ffio_copy_url_options() (aviobuf.c) kopiert
         * fuer alle intern von hls.c nachgeladenen Segmente/Sub-Playlists
         * explizit "rw_timeout" (nicht "timeout"), das bisher nie gesetzt
         * wurde und defaultmaessig 0 (=deaktiviert) ist. Dadurch griff bei
         * einem haengenden Read innerhalb eines HLS-Segment-/Playlist-Abrufs
         * kein Timeout, egal was bei "timeout" stand. */
        av_dict_set(&avio_opts, "rw_timeout", num, 0);
        av_dict_set(&avio_opts, "reconnect", "1", 0);
        /* Dieses FFmpeg setzt keinen Browser-User-Agent als Standard fuer
         * libavformats HTTP-Protokoll, ohne eigenen geht deshalb "Lavf/<Version>"
         * raus, was manche Server mit einem stillen 403 blocken. -u (bzw.
         * -f user_agent=...) ersetzt ihn, eine per -h mitgegebene User-Agent-
         * Zeile geht beiden vor, genau wie bei libavformat selbst. */
        if (!av_dict_get(avio_opts, "user_agent", NULL, 0))
        {
            av_dict_set(&avio_opts, "user_agent", DEFAULT_HTTP_USER_AGENT, 0);
        }
        /* Manche HLS-Origins (z.B. ARD) liefern deutlich kleinere Playlists,
         * wenn Kompression angeboten wird -- FFmpeg kann gzip/deflate zwar
         * dekodieren (zlib ist eingebunden), fordert es aber nie selbst an.
         * Bei sehr grossen Live-Playlists kann das den Download unter
         * Netzwerklast von mehreren Sekunden auf Bruchteile davon senken. */
        av_dict_set(&avio_opts, "headers", "Accept-Encoding: gzip\r\n", AV_DICT_APPEND);

        if (context->playback->isTSLiveMode) // special mode for live TS stream with skip packet
        {
            av_dict_set(&avio_opts, "seekable", "0", 0);
            av_dict_set(&avio_opts, "reconnect_at_eof", "1", 0);
            av_dict_set(&avio_opts, "reconnect_streamed", "1", 0);
        }

        if( strncmp(filename, "http://127.0.0.1", 16) == 0 )
        {
            /* Header, die ArchivCZSK selbst per -h uebergibt, enden nicht
             * zwingend auf CRLF (ServiceApp selbst haengt beim Bauen des
             * -h-Strings immer \r\n an, ArchivCZSK ruft exteplayer3 hier
             * aber direkt auf, an ServiceApp vorbei). Ohne Trenner verklebt
             * der folgende AV_DICT_APPEND den neuen Header mit dem letzten
             * vorhandenen zu einer einzigen kaputten Zeile, wodurch
             * ArchivCZSK bestimmte Inhalte danach nicht mehr abspielen
             * konnte (Upstream-PR skyjet18/exteplayer3#2). */
            AVDictionaryEntry *hdr = av_dict_get(avio_opts, "headers", NULL, 0);
            if (hdr && hdr->value && hdr->value[0])
            {
                size_t hlen = strlen(hdr->value);
                if (hlen < 2 || hdr->value[hlen - 2] != '\r' || hdr->value[hlen - 1] != '\n')
                {
                    av_dict_set(&avio_opts, "headers", "\r\n", AV_DICT_APPEND);
                }
            }
            /* when using with ArchivCZSK, then indicate DRM support */
            av_dict_set(&avio_opts, "headers", "X-DRM-Api-Level: 1\r\n", AV_DICT_APPEND);
        }
    }

    if (g_hls_quality_mode != 0) {
        char num[16];
        sprintf(num, "%d", g_hls_quality_mode);
        av_dict_set(&avio_opts, "hls_quality_mode", num, 0);
    }
    if (g_hls_audio_default_only) {
        av_dict_set(&avio_opts, "hls_audio_default_only", "1", 0);
    }
    /* An der Live-Kante wartet FFmpegs HLS-Demuxer (hls.c) auf ein neues
     * Segment, bricht dabei aber nach nur "max_reload" Versuchen (Standard 3,
     * je reload_interval = halbe Segmentdauer) mit einem falschen EOF ab -
     * behandelt exteplayer3 das bisher wie ein reguläres Stream-Ende und beendet die
     * Wiedergabe komplett. Bei Sendern mit sehr grossen, staendig wachsenden
     * "EVENT"-Playlists (z.B. TVO) reicht diese kurze Toleranz nicht immer
     * aus, wenn das CDN die aktualisierte Playlist mit ein paar Sekunden
     * Verzoegerung ausliefert. Deutlich hoeherer Wert, damit kurze CDN-
     * Verzoegerungen an der Live-Kante nicht sofort zum Abbruch fuehren. */
    av_dict_set(&avio_opts, "max_reload", "100", 0);

    pavio_opts = &avio_opts;

    if ((err = open_input_retrying(context, AVIdx, filename, fmt, pavio_opts)) != 0)
    {
        if (rtmp_proto_impl == 0 && //err == AVERROR_UNKNOWN &&
            rtmpProtoImplType == RTMP_NATIVE &&
            numOfRTMPImpl > 1)
        {
            // retry with librtmp
            err = avformat_open_input(&avContextTab[AVIdx], filename+2, fmt, pavio_opts);
            // filename2 - another memory leak, and also only once, so does not matter
        }

        if (err != 0)
        {
            char error[512];

            open_log_interrupted(context->playback, err);
            ffmpeg_err("avformat_open_input failed %d (%s)\n", err, filename);
            av_strerror(err, error, 512);
            E2iSendMsg("{\"FF_ERROR\":{\"msg\":\"%s\",\"code\":%i}}\n", error, err);

            if(avio_opts != NULL)
            {
                av_dict_free(&avio_opts);
            }
            return cERR_CONTAINER_FFMPEG_OPEN;
        }
    }
    /* Nicht konsumierte Optionen nach erfolgreichem Open freigeben (skyjet18 fc4f6f3) */
    av_dict_free(&avio_opts);

    if (AVIdx == 0)
        context->playback->isDash = (avContextTab[0]->iformat &&
            !strcmp(avContextTab[0]->iformat->name, "dash")) ? 1 : 0;

    //ffmpeg5: error: assignment of member 'flags' in read-only object -> so commented out next line
    //avContextTab[AVIdx]->iformat->flags |= AVFMT_SEEK_TO_PTS;
    /* AVFMT_FLAG_DISCARD_CORRUPT: Live-Mitschnitt mit -L AV_DEBUG_LEVEL:24
     * zeigte bei Werbe-Uebergaengen mancher HLS-Live-Streams wiederholten
     * TS-Sync-Verlust (mpegts.c wechselt wild zwischen 188/192/204 Byte
     * Paketgroesse), der zu "Packet corrupt"- und "Invalid timestamps"-
     * Meldungen fuehrt - ff_parse_pes_pts() validiert keine Marker-Bits und
     * interpretiert bei falschem Byte-Offset Zufallsbytes als PTS/DTS nahe
     * 2^33 (deckt sich mit dem separat gefundenen ~8,58-Mrd.-Sprung, siehe
     * resolveAndCachePtsOffset()). Dieses Flag laesst FFmpeg als korrupt
     * erkannte Pakete selbst verwerfen, bevor sie die eigene PTS-Logik
     * erreichen. Wird laut hls.c:2367 (pls->ctx->flags |= s->flags &
     * ~AVFMT_FLAG_CUSTOM_IO) zuverlaessig an die inneren HLS-Sub-Kontexte
     * weitergereicht. */
    avContextTab[AVIdx]->flags = AVFMT_FLAG_GENPTS | AVFMT_FLAG_DISCARD_CORRUPT;

    /* Preselection is now handled natively in FFmpeg's hls.c using dictionary options */

    if (context->playback->noprobe)
    {
        wrapped_set_max_analyze_duration(avContextTab[AVIdx], 1);
    }

    ffmpeg_printf(20, "find_streaminfo\n");

    if (avformat_find_stream_info(avContextTab[AVIdx], NULL) < 0)
    {
        ffmpeg_err("Error avformat_find_stream_info\n");
    }

    mpegts_latm_codec_fix(avContextTab[AVIdx]);

//for buffered io
    if(avContextTab[AVIdx] != NULL && avContextTab[AVIdx]->pb != NULL && !context->playback->isTSLiveMode)
    {
        ffmpeg_real_read_org = avContextTab[AVIdx]->pb->read_packet;
        
        if(0 ==AVIdx && strstr(filename, "://") != 0 && 
           strncmp(filename, "file://", 7) != 0)
        {
            if(ffmpeg_buf_size > 0 && ffmpeg_buf_size > FILLBUFDIFF + FILLBUFPAKET)
            {
                if(avContextTab[AVIdx] != NULL && avContextTab[AVIdx]->pb != NULL)
                {
                    ffmpeg_buf = av_malloc(ffmpeg_buf_size);

                    if(ffmpeg_buf != NULL)
                    {
                        ffmpeg_printf(10, "buffer size=%d\n", ffmpeg_buf_size);
                        
                        ffmpeg_read_org = avContextTab[AVIdx]->pb->read_packet;
                        avContextTab[AVIdx]->pb->read_packet = ffmpeg_read;
                        ffmpeg_seek_org = avContextTab[AVIdx]->pb->seek;
                        avContextTab[AVIdx]->pb->seek = ffmpeg_seek;
                        ffmpeg_buf_read = ffmpeg_buf;
                        ffmpeg_buf_write = ffmpeg_buf;

                        //fill buffer
                        ffmpeg_filler(context, -1, NULL, 0);
                        ffmpeg_start_fillerTHREAD(context);
                    }
                }
            }
        }
        else if (progressive_playback)
        {
            avContextTab[AVIdx]->pb->read_packet = ffmpeg_read_wrapper;
        }
    }
//for buffered io (end)
    
    return 0;
}

/* The chapters of the main input (avContextTab[0]) for c_l, taken at the
 * open. The command loop reads them under their own lock: the container lock
 * is held by the play thread while a read waits for the network. */
static pthread_mutex_t chapters_mutex = PTHREAD_MUTEX_INITIALIZER;
static ContainerChapter_t *chapters = NULL;
static int32_t chaptersCount = 0;

static int compare_chapters(const void *a, const void *b)
{
    const ContainerChapter_t *x = a;
    const ContainerChapter_t *y = b;

    if (x->start_ms != y->start_ms)
        return x->start_ms < y->start_ms ? -1 : 1;
    return x->index < y->index ? -1 : (x->index > y->index);
}

static void chapters_free(void)
{
    int32_t i;

    pthread_mutex_lock(&chapters_mutex);
    for (i = 0; i < chaptersCount; ++i)
        free(chapters[i].title);
    free(chapters);
    chapters = NULL;
    chaptersCount = 0;
    pthread_mutex_unlock(&chapters_mutex);
}

static int64_t chapter_ms(int64_t time, AVRational time_base, int64_t origin_us)
{
    int64_t us = av_rescale_q_rnd(time, time_base, AV_TIME_BASE_Q, AV_ROUND_DOWN);

    us = av_sat_sub64(us, origin_us);
    return us > 0 ? us / 1000 : 0;
}

/* --cover <path>: export embedded cover (ID3 APIC, FLAC/Ogg picture, MP4 covr,
 * Matroska cover attachment) raw to /tmp without decoding or touching video0. */
#define COVER_MAX_SIZE (4 * 1024 * 1024)
static char *g_cover_path = NULL;

int cover_path_set(const char *path)
{
    av_freep(&g_cover_path);
    if (!path || !path[0])
        return -1;
    if (strncmp(path, "/tmp/", 5) != 0 || path[5] == '\0' || strstr(path, "..") != NULL)
    {
        ffmpeg_err("invalid cover path (must be inside /tmp): %s\n", path);
        return -1;
    }
    size_t len = strlen(path);
    if (path[len - 1] == '/')
        return -1;
    g_cover_path = av_strdup(path);
    if (!g_cover_path)
    {
        ffmpeg_err("cannot allocate the cover path\n");
        return -1;
    }
    return 0;
}

static void cover_cleanup(void)
{
    if (g_cover_path)
    {
        if (unlink(g_cover_path) && errno != ENOENT)
            ffmpeg_err("cannot remove cover %s: %s\n", g_cover_path, strerror(errno));
    }
}

/* Validate basic JPEG (SOI + EOI) or PNG (signature + IHDR + IEND) structure
 * without decoding the image. Rejects truncated or non-image payloads. */
static const char *cover_type(const uint8_t *data, int size)
{
    if (!data || size < 32)
        return "bin";
    if (data[0] == 0xFF && data[1] == 0xD8 && data[2] == 0xFF)
    {
        int start = size > 4096 ? size - 4096 : 3;
        for (int i = size - 2; i >= start; --i)
        {
            if (data[i] == 0xFF && data[i + 1] == 0xD9)
                return "jpeg";
        }
        return "bin";
    }
    if (size >= 33 && !memcmp(data, "\x89PNG\r\n\x1a\n", 8) && !memcmp(data + 12, "IHDR", 4))
    {
        int start = size > 64 ? size - 64 : 16;
        for (int i = size - 4; i >= start; --i)
        {
            if (!memcmp(data + i, "IEND", 4))
                return "png";
        }
        return "bin";
    }
    return "bin";
}

/* Prefer front cover: ID3v2/FLAC picture type 3 or Matroska cover.* filename */
static int cover_front(AVStream *stream)
{
    AVDictionaryEntry *tag = av_dict_get(stream->metadata, "comment", NULL, 0);
    if (tag && !strcasecmp(tag->value, "Cover (front)"))
        return 1;
    tag = av_dict_get(stream->metadata, "filename", NULL, 0);
    return tag && !strncasecmp(tag->value, "cover", 5);
}

/* Write to a PID-unique temp file and rename atomically into place. */
static int cover_write(const char *path, const uint8_t *data, int size)
{
    char tmp[512];
    int nlen = snprintf(tmp, sizeof(tmp), "%s.%d.tmp", path, (int)getpid());
    const uint8_t *p = data;
    size_t left = (size_t)size;
    int fd, err = 0;
    if (nlen <= 0 || (size_t)nlen >= sizeof(tmp))
        return AVERROR(ENAMETOOLONG);
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        err = errno;
    else
        (void)fchmod(fd, 0644);
    while (fd >= 0 && left)
    {
        ssize_t n = write(fd, p, left);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
        {
            err = n < 0 ? errno : EIO;
            break;
        }
        p += n;
        left -= (size_t)n;
    }
    if (fd >= 0 && close(fd) && !err)
        err = errno;
    if (fd >= 0 && !err && rename(tmp, path))
        err = errno;
    if (fd >= 0 && err)
        unlink(tmp);
    if (err)
        ffmpeg_err("cannot write the cover to %s: %s\n", path, strerror(err));
    return err ? AVERROR(err) : 0;
}

static void cover_export(void)
{
    const uint8_t *data = NULL;
    const char *ctype = NULL;
    int size = 0, width = 0, height = 0, best = 0;
    uint32_t c;
    unsigned int i;
    if (!g_cover_path)
        return;
    for (c = 0; c < IPTV_AV_CONTEXT_MAX_NUM && avContextTab[c]; c++)
    {
        AVFormatContext *av = avContextTab[c];
        for (i = 0; i < av->nb_streams; i++)
        {
            AVStream *stream = av->streams[i];
            AVCodecParameters *par = get_codecpar(stream);
            const uint8_t *d;
            const char *t;
            int s, score;
            if (stream->disposition & AV_DISPOSITION_ATTACHED_PIC)
            {
                d = stream->attached_pic.data;
                s = stream->attached_pic.size;
                score = 2 + cover_front(stream);
            }
            else if (par->codec_type == AVMEDIA_TYPE_ATTACHMENT && cover_front(stream))
            {
                d = par->extradata;
                s = par->extradata_size;
                score = 1;
            }
            else
                continue;
            if (!d || s <= 0 || score <= best)
                continue;
            if (s > COVER_MAX_SIZE)
            {
                ffmpeg_err("cover of stream %u: %d bytes, more than %d, not written\n", i, s, COVER_MAX_SIZE);
                continue;
            }
            t = cover_type(d, s);
            if (!strcmp(t, "bin"))
            {
                ffmpeg_err("cover of stream %u: invalid or corrupt image data (%d bytes), skipped\n", i, s);
                continue;
            }
            best = score;
            data = d;
            ctype = t;
            size = s;
            width = par->codec_type == AVMEDIA_TYPE_VIDEO && par->width > 0 ? par->width : 0;
            height = par->codec_type == AVMEDIA_TYPE_VIDEO && par->height > 0 ? par->height : 0;
        }
    }
    if (data && cover_write(g_cover_path, data, size) == 0)
    {
        char escFile[600];
        strncpy(escFile, jsonEscapeMeta(g_cover_path), sizeof(escFile) - 1);
        escFile[sizeof(escFile) - 1] = '\0';
        E2iSendMsg("{\"cover\":{\"file\":\"%s\",\"type\":\"%s\",\"w\":%d,\"h\":%d,\"size\":%d}}\n",
                   escFile, ctype, width, height, size);
        return;
    }
    cover_cleanup();
    E2iSendMsg("{\"cover\":{}}\n");
}

static void chapters_take(const AVFormatContext *avContext)
{
    ContainerChapter_t *list = NULL;
    int32_t count = 0;
    unsigned int i;
    int64_t origin_us;

    chapters_free();
    if (!avContext || !avContext->nb_chapters || !avContext->chapters)
        return;
    origin_us = avContext->start_time != AV_NOPTS_VALUE ? avContext->start_time : 0;
    if (avContext->nb_chapters > INT32_MAX / sizeof(*list))
        return;
    list = calloc(avContext->nb_chapters, sizeof(*list));
    if (!list)
    {
        ffmpeg_err("out of memory for %u chapters\n", avContext->nb_chapters);
        return;
    }
    for (i = 0; i < avContext->nb_chapters; ++i)
    {
        const AVChapter *ch = avContext->chapters[i];
        const AVDictionaryEntry *title;

        if (!ch || ch->start == AV_NOPTS_VALUE || ch->time_base.num <= 0 || ch->time_base.den <= 0)
            continue;
        title = av_dict_get(ch->metadata, "title", NULL, 0);
        list[count].title = strdup(title && title->value ? title->value : "");
        if (!list[count].title)
            break;
        list[count].start_ms = chapter_ms(ch->start, ch->time_base, origin_us);
        if (ch->end == AV_NOPTS_VALUE || ch->end < ch->start)
            list[count].end_ms = list[count].start_ms;
        else
            list[count].end_ms = chapter_ms(ch->end, ch->time_base, origin_us);
        list[count].index = (int32_t)i;
        count += 1;
    }
    qsort(list, count, sizeof(*list), compare_chapters);
    ffmpeg_printf(10, "%d chapters\n", count);

    pthread_mutex_lock(&chapters_mutex);
    chapters = list;
    chaptersCount = count;
    pthread_mutex_unlock(&chapters_mutex);
}

int32_t container_ffmpeg_chapters(void (*fn)(void *opaque, int32_t id, const ContainerChapter_t *chapter), void *opaque)
{
    int32_t i;
    int32_t count;

    pthread_mutex_lock(&chapters_mutex);
    count = chaptersCount;
    for (i = 0; fn && i < count; ++i)
        fn(opaque, i, &chapters[i]);
    pthread_mutex_unlock(&chapters_mutex);
    return count;
}

int32_t container_ffmpeg_init(Context_t *context, PlayFiles_t *playFilesNames)
{
    int32_t err = 0;

    ffmpeg_printf(10, ">\n");

    if (playFilesNames == NULL) 
    {
        ffmpeg_err("playFilesNames NULL\n");
        return cERR_CONTAINER_FFMPEG_NULL;
    }
    
    if (playFilesNames->szFirstFile == NULL) 
    {
        ffmpeg_err("playFilesNames->szFirstFile NULL\n");
        return cERR_CONTAINER_FFMPEG_NULL;
    }

    if (context == NULL) 
    {
        ffmpeg_err("context NULL\n");
        return cERR_CONTAINER_FFMPEG_NULL;
    }

    ffmpeg_printf(10, "filename %s\n", playFilesNames->szFirstFile);
    if(playFilesNames->szSecondFile)
    {
        ffmpeg_printf(10, "second filename %s\n", playFilesNames->szSecondFile);
    }

    if (isContainerRunning) 
    {
        ffmpeg_err("ups already running?\n");
        return cERR_CONTAINER_FFMPEG_RUNNING;
    }

    /* initialize ffmpeg */
    wrapped_register_all();
    avformat_network_init();

    if(AV_DEBUG_LEVEL > 0)
    {
        av_log_set_level( AV_DEBUG_LEVEL );
    }
    else
    {
        av_log_set_callback( ffmpeg_silen_callback );
    }

    context->playback->abortRequested = 0;
    int32_t res = container_ffmpeg_init_av_context(context, playFilesNames->szFirstFile, playFilesNames->iFirstFileSize, \
                                                   playFilesNames->szFirstMoovAtomFile, playFilesNames->iFirstMoovAtomOffset, 0);
    if(0 != res)
    {
        return res;
    }

    if(playFilesNames->szSecondFile && playFilesNames->szSecondFile[0] != '\0')
    {
        res = container_ffmpeg_init_av_context(context, playFilesNames->szSecondFile, playFilesNames->iSecondFileSize, \
                                               playFilesNames->szSecondMoovAtomFile, playFilesNames->iSecondMoovAtomOffset, 1);
    }
    
    if(0 != res)
    {
        return res;
    }
    
    terminating = 0;
    latestPts = 0;
    latest_pts_publish();
    audio_live_reset();
    isContainerRunning = 1;
    chapters_take(avContextTab[0]);
    res = container_ffmpeg_update_tracks(context, playFilesNames->szFirstFile, 1);
    if (res == cERR_CONTAINER_FFMPEG_NO_ERROR)
    {
        cover_export();
    }
    g_hls_await_audio = (res == 0 && avContextTab[0] && avContextTab[0]->iformat &&
                         !strncmp(avContextTab[0]->iformat->name, "hls", 3) &&
                         !context->playback->isAudio) ? 1 : 0;
    return res;
}

/* Naechsten UTF-8 Codepoint dekodieren, *p wird hinter die gelesene
 * Sequenz gesetzt. Ungueltige Fortsetzungsbytes liefern U+FFFD und lassen
 * *p auf dem kaputten Byte stehen (kein Pointer-Ueberlauf, Aufrufer bricht
 * dann ueber den naechsten is_renderable-Check sauber ab). */
static uint32_t utf8_next_codepoint(const unsigned char **p)
{
    unsigned char c = **p;
    if (c == 0)
    {
        return 0;
    }
    (*p)++;
    if (c < 0x80)
    {
        return c;
    }
    else if ((c & 0xE0) == 0xC0)
    {
        unsigned char c2 = **p;
        if ((c2 & 0xC0) != 0x80) return 0xFFFD;
        (*p)++;
        return ((uint32_t)(c & 0x1F) << 6) | (c2 & 0x3F);
    }
    else if ((c & 0xF0) == 0xE0)
    {
        unsigned char c2 = **p; if ((c2 & 0xC0) != 0x80) return 0xFFFD;
        unsigned char c3 = *(*p + 1); if ((c3 & 0xC0) != 0x80) return 0xFFFD;
        *p += 2;
        return ((uint32_t)(c & 0x0F) << 12) | ((uint32_t)(c2 & 0x3F) << 6) | (c3 & 0x3F);
    }
    else if ((c & 0xF8) == 0xF0)
    {
        unsigned char c2 = **p; if ((c2 & 0xC0) != 0x80) return 0xFFFD;
        unsigned char c3 = *(*p + 1); if ((c3 & 0xC0) != 0x80) return 0xFFFD;
        unsigned char c4 = *(*p + 2); if ((c4 & 0xC0) != 0x80) return 0xFFFD;
        *p += 3;
        return ((uint32_t)(c & 0x07) << 18) | ((uint32_t)(c2 & 0x3F) << 12) | ((uint32_t)(c3 & 0x3F) << 6) | (c4 & 0x3F);
    }
    return 0xFFFD;
}

/* Prueft, ob alle Codepoints eines title-Tags im Skin-Font darstellbar
 * sind, statt jeden title-Tag blind zu uebernehmen. Live an echten
 * Font-Dateien per fontTools vermessen (nicht nur die cmap-Tabelle,
 * sondern ob die gemappten Glyphen echte Konturen haben): Latein (inkl.
 * Erweitert A/B), Griechisch und Kyrillisch (Basisblock, NICHT Cyrillic
 * Supplement - 0% abgedeckt) sind durchgehend vorhanden. Devanagari/
 * Tamil/Telugu/Thai/CJK/Hangul sind zu 0% abgedeckt und bleiben deshalb
 * aussen vor - fuer solche Titel wird auf den ISO-Sprachcode
 * zurueckgefallen, den Enigma2 selbst lesbar uebersetzt (z.B. "Chinese",
 * "Thai"). Bewusst NICHT der volle 0x0370-0x05FF-Bereich wie in einem
 * ersten Entwurf: das haette auch Armenisch (0x0530-058F, 0% abgedeckt)
 * und Cyrillic Supplement (0x0500-052F, ebenfalls 0%) als "darstellbar"
 * durchgelassen.
 *
 * Hebraeisch (0x0590-05FF) ist NICHT in der Allowlist: Enigma2s eigene
 * font_arabic.cpp shaped nur arabische Buchstaben vor fribidi_log2vis
 * (lib/gdi/font.cpp), fuer Hebraeisch fehlt das - live reproduziert, dass
 * eine hebraeische Spur im Untertitel-Auswahlmenue trotz vorhandener
 * Glyphen leer/auf Breite 0 geclippt bleibt. Das ist ein
 * Enigma2-Core-Problem, unabhaengig vom Skin.
 *
 * Arabisch (0x0600-06FF + Presentation Forms 0xFB50-FDFF/0xFE70-FEFF) war
 * in einer frueheren Fassung noch mit drin (ein verbreiteter Standard-Font
 * hatte dort vollstaendige Abdeckung, Enigma2s font_arabic.cpp shaped
 * Arabisch korrekt). Es stellte sich aber heraus, dass das SKIN-abhaengig
 * ist: mehrere verbreitete VTi-Skins haben in ihren eigenen Fonts 0%
 * Arabisch-Abdeckung, die Spur blieb dort als leere Zeile im Menue stehen
 * (per fontTools gegen die echten Skin-Fonts verifiziert). Anders als bei
 * Hebraeisch ist das also kein universeller Enigma2-Bug, sondern eine
 * Font-Frage pro Skin - da Skins mit tatsaechlicher Arabisch-Abdeckung in
 * der Praxis selten zu sein scheinen, ist Arabisch hier trotzdem bewusst
 * raus und faellt auf den ISO-Code ("Arabic") zurueck, um die haeufigere
 * leere Zeile zu vermeiden. */
static int is_renderable_in_skin_font(const char *str)
{
    const unsigned char *p = (const unsigned char *)str;

    if (!str || !*str)
    {
        return 0;
    }

    while (*p)
    {
        uint32_t cp = utf8_next_codepoint(&p);

        if (cp <= 0x024F) continue;                     /* Basis-Latein + Latein Erweitert A/B */
        if (cp >= 0x2000 && cp <= 0x206F) continue;      /* Allgemeine Interpunktion (Anfuehrungszeichen, Gedankenstrich, ...) */
        if (cp >= 0x0370 && cp <= 0x03FF) continue;      /* Griechisch */
        if (cp >= 0x0400 && cp <= 0x04FF) continue;      /* Kyrillisch (Basisblock) */

        return 0;
    }
    return 1;
}

/* Case-insensitive Teilstring-Suche ohne strcasestr() (GNU-Erweiterung,
 * braucht _GNU_SOURCE - in dieser Datei nicht gesetzt, andere Dateien im
 * selben Projekt setzen es gezielt pro Datei). Nur fuer kurze title-Tags
 * (z.B. "German (Forced)") gedacht, kein Performance-Pfad. */
static int str_contains_case_insensitive(const char *haystack, const char *needle)
{
    size_t h_len = strlen(haystack);
    size_t n_len = strlen(needle);
    size_t i;

    if (n_len == 0 || n_len > h_len)
    {
        return 0;
    }

    for (i = 0; i <= h_len - n_len; ++i)
    {
        if (!strncasecmp(haystack + i, needle, n_len))
        {
            return 1;
        }
    }
    return 0;
}

/* Ein Stream, dessen Codec noch nicht bekannt ist (codec_id NONE, siehe
 * Kommentar zum SSAI-"user private" stream_type weiter unten in
 * container_ffmpeg_update_tracks()), bleibt dort absichtlich offen, damit
 * FFmpegs eigene Auto-Erkennung ueberhaupt laufen kann. FFmpeg liefert
 * waehrend des Probings kein Paket dieses Streams; kommt trotzdem eines mit
 * weiterhin codec_id NONE an, hat das Probing nichts gefunden, der Stream
 * wird jetzt verworfen (Rueckgabe 1, Paket ist zu verwerfen), damit er ab
 * hier keine weiteren Lesekosten mehr verursacht.
 * Uebernommen aus skyjet18/exteplayer3 61b8720 (dort als Ergaenzung zum
 * eigenen, bereits vorhandenen Offenhalten uebernommen). */
static int unprobed_stream_ended(AVStream *stream)
{
    enum AVMediaType type = get_codecpar(stream)->codec_type;
    if (stream->discard == AVDISCARD_ALL ||
        get_codecpar(stream)->codec_id != AV_CODEC_ID_NONE ||
        type == AVMEDIA_TYPE_AUDIO || type == AVMEDIA_TYPE_VIDEO ||
        type == AVMEDIA_TYPE_SUBTITLE)
        return 0;
    stream->discard = AVDISCARD_ALL;
    ffmpeg_printf(10, "stream %d: codec not found by probing, discarded\n", stream->index);
    return 1;
}

/* Bandbreite einer DASH-Audio-Repraesentation aus dem Manifest, sonst die
 * Bitrate der Codec-Parameter, 0 falls unbekannt. */
static int64_t dash_audio_bandwidth(AVStream *stream)
{
    AVDictionaryEntry *bw_entry = av_dict_get(stream->metadata, "variant_bitrate", NULL, 0);
    int64_t rate = bw_entry ? strtoll(bw_entry->value, NULL, 10) : 0;
    if (rate <= 0 && get_codecpar(stream)->bit_rate > 0)
        rate = get_codecpar(stream)->bit_rate;
    return rate;
}

/* > 0 wenn Audio-Track a der bessere Start-Track ist, < 0 wenn b, 0 bei
 * Gleichstand: zuerst Disposition (kein Hoer-/Sehbehinderten-Track, dann
 * default), dann ob der Track vom Hardware-Decoder der Box genommen wird
 * statt per Software decodiert (ein eigenes Transcoding-Feature gibt es
 * nicht, daher nur inject_as_pcm statt zusaetzlich transcode wie upstream),
 * dann Kanalzahl, dann Bandbreite. g_hls_quality_mode == 1 (niedrigste
 * Qualitaet) bevorzugt weniger Kanaele und weniger Bandbreite.
 * Der Hardware-Decoder-Vorrang kommt bewusst vor der Kanalzahl: Auf Vu+-
 * Boxen kommt der PCM-Software-Decoder-Pfad ueber HDMI nur als PCM 2.0 raus,
 * ein per Software decodierter 5.1-Track bringt also keinen Mehrkanalton,
 * nur CPU-Last. Uebernommen aus skyjet18/exteplayer3 c9fa463 (Idee von
 * neutrino-images/ni-libstb-hal ce94a37). */
static int dash_audio_compare(const Track_t *a, const Track_t *b)
{
    AVStream *sa = (AVStream *)a->stream, *sb = (AVStream *)b->stream;
    int da = !(sa->disposition & (AV_DISPOSITION_HEARING_IMPAIRED | AV_DISPOSITION_VISUAL_IMPAIRED)) +
             !!(sa->disposition & AV_DISPOSITION_DEFAULT);
    int db = !(sb->disposition & (AV_DISPOSITION_HEARING_IMPAIRED | AV_DISPOSITION_VISUAL_IMPAIRED)) +
             !!(sb->disposition & AV_DISPOSITION_DEFAULT);
    int ha = !a->inject_as_pcm;
    int hb = !b->inject_as_pcm;
#if HAVE_CH_LAYOUT
    int channelsA = get_codecpar(sa)->ch_layout.nb_channels;
    int channelsB = get_codecpar(sb)->ch_layout.nb_channels;
#else
    int channelsA = get_codecpar(sa)->channels;
    int channelsB = get_codecpar(sb)->channels;
#endif
    int64_t ba = dash_audio_bandwidth(sa), bb = dash_audio_bandwidth(sb);
    int lowest = g_hls_quality_mode == 1;

    if (da != db)
        return da > db ? 1 : -1;
    if (ha != hb)
        return ha ? 1 : -1;
    if (channelsA > 0 && channelsB > 0 && channelsA != channelsB)
        return (channelsA > channelsB) != lowest ? 1 : -1;
    if (ba != bb)
        return (ba > bb) != lowest ? 1 : -1;
    return 0;
}

/* MPEG-DASH exportiert jede Audio-Repraesentation als eigenen Track, in
 * Manifest-Reihenfolge. Ohne explizit angeforderten Track startete bisher
 * immer die erste Repraesentation, auch wenn das Manifest danach eine
 * 5.1- oder hoeherbitratige Repraesentation derselben Sprache anbietet
 * (z.B. Stereo-AAC zuerst, 5.1-AC-3/E-AC-3 danach). Waehlt jetzt per
 * dash_audio_compare() die beste Repraesentation der Sprache des zuerst
 * gefundenen Tracks. Die Sprachgruppierung laeuft bewusst ueber das rohe
 * "language"-Metadatum des Streams, NICHT ueber Track_t.Name: bei mehreren
 * Tracks derselben Sprache haengt eigener Code dort ein
 * Unterscheidungssuffix an (" [1]", " [2]", siehe weiter unten in
 * container_ffmpeg_update_tracks()), das jeden Track zu einem Unikat machen
 * und die Gruppierung leerlaufen lassen wuerde. */
/* Sprachcodes als gleiche Sprache werten: case-insensitive, und ein Code aus
 * dem ISO-639-2-Local-Use-Bereich ("q" + Zweibuchstaben-Code, z.B. "qde" fuer
 * eine deutsche Dolby-Spur, wie manche Sender das taggen) zaehlt als dieser
 * Zweibuchstaben-Code. Nur fuer den Vergleich, der Track behaelt seinen
 * Namen. Uebernommen aus skyjet18/exteplayer3 6d73858 (TangoCash). */
static const char *lang_base(const char *lang)
{
    if (lang == NULL)
        return "";
    if (strlen(lang) == 3 && (lang[0] == 'q' || lang[0] == 'Q') &&
        isalpha((unsigned char)lang[1]) && isalpha((unsigned char)lang[2]))
        return lang + 1;
    return lang;
}

static int lang_equal(const char *a, const char *b)
{
    return !strcasecmp(lang_base(a), lang_base(b));
}

static int32_t select_dash_audio(Track_t *tracks, int32_t count, int32_t first)
{
    AVFormatContext *av;
    AVDictionaryEntry *rep, *langEntry;
    const char *lang;
    int32_t best = first, i;

    if (first < 0 || first >= count || !tracks[first].stream ||
        tracks[first].AVIdx < 0 || tracks[first].AVIdx >= IPTV_AV_CONTEXT_MAX_NUM)
        return first;
    av = avContextTab[tracks[first].AVIdx];
    if (!av || !av->iformat || strcmp(av->iformat->name, "dash") || g_sel_program_id > 0)
        return first;
    rep = av_dict_get(g_avio_opts, "audio_rep_index", NULL, 0);
    if (rep && atoi(rep->value) >= 0)
        return first;
    langEntry = av_dict_get(((AVStream *)tracks[first].stream)->metadata, "language", NULL, 0);
    lang = langEntry ? langEntry->value : "";
    for (i = first + 1; i < count; i++)
    {
        AVDictionaryEntry *iLangEntry;
        if (tracks[i].pending || tracks[i].Id < 0 || !tracks[i].stream ||
            tracks[i].AVIdx != tracks[first].AVIdx)
            continue;
        iLangEntry = av_dict_get(((AVStream *)tracks[i].stream)->metadata, "language", NULL, 0);
        if (!lang_equal(iLangEntry ? iLangEntry->value : "", lang))
            continue;
        if (dash_audio_compare(&tracks[i], &tracks[best]) > 0)
            best = i;
    }
    if (best != first)
        ffmpeg_printf(1, "DASH: audio track %d instead of the first %d (better representation of the same language)\n",
                      tracks[best].Id, tracks[first].Id);
    return best;
}

int32_t container_ffmpeg_update_tracks(Context_t *context, char *filename, int32_t initial)
{
    Track_t *currAudioTrack = NULL;
    Track_t *currSubtitleTrack = NULL;
    uint32_t addedVideoTracksCount = 0;
    
    if (terminating)
    {
        return cERR_CONTAINER_FFMPEG_NO_ERROR;
    }
    
    getMutex_wr(__FILE__, __FUNCTION__,__LINE__);
    
    if (initial && context->manager->subtitle)
    {
        context->manager->subtitle->Command(context, MANAGER_GET_TRACK, &currSubtitleTrack);
    }

    if (context->manager->audio)
    {
        context->manager->audio->Command(context, MANAGER_GET_TRACK, &currAudioTrack);
    }

    if (context->manager->video)
    {
        context->manager->video->Command(context, MANAGER_INIT_UPDATE, NULL);
    }
    
    if (context->manager->audio)
    {
        context->manager->audio->Command(context, MANAGER_INIT_UPDATE, NULL);
    }
    
#if 0
    if (context->manager->subtitle)
    {
        context->manager->subtitle->Command(context, MANAGER_INIT_UPDATE, NULL);
    }
#endif

    ffmpeg_printf(20, "dump format\n");
    av_dump_format(avContextTab[0], 0, filename, 0);
    
    
    uint32_t cAVIdx = 0;
    for(cAVIdx=0; cAVIdx<IPTV_AV_CONTEXT_MAX_NUM; cAVIdx+=1)
    {
        if(NULL == avContextTab[cAVIdx])
        {
            break;
        }
        AVFormatContext *avContext = avContextTab[cAVIdx];
        uint32_t *stream_index = NULL;
        uint32_t nb_stream_indexes = 0;
        
        ffmpeg_printf(1, "cAVIdx[%d]: number of streams: %d\n", cAVIdx, avContext->nb_streams);
        
        if (avContext->nb_programs > 0)
        {
            uint32_t n = 0;
            ffmpeg_printf(1, "cAVIdx[%d]: stream with multi programs: num of programs %d\n", cAVIdx, avContext->nb_programs);

            if (g_sel_program_id <= 0)
            {
                /* Pick the variant with the lowest/highest advertised HLS
                 * bandwidth instead of just the first one with a video stream.
                 * Mode 0 (auto, no explicit -Q from the caller) is treated the
                 * same as mode 2 (highest) below: a caller that never asked for
                 * a specific quality almost certainly did not intend "whatever
                 * happens to be listed first in the playlist" either - that was
                 * only ever an implementation accident, not a deliberate choice,
                 * and it silently picked the lowest quality for every caller
                 * that invokes exteplayer3 directly without going through
                 * serviceapp's own hls_quality_mode setting. */
                AVProgram *best = NULL;
                int64_t best_bandwidth = -1;

                for (n = 0; n < avContext->nb_programs; n++)
                {
                    AVProgram *p = avContext->programs[n];
                    uint32_t m = 0;
                    int hasVideo = 0;
                    AVDictionaryEntry *bw_entry;
                    int64_t bandwidth;

                    if (!p->nb_stream_indexes)
                        continue;

                    for (m = 0; m < p->nb_stream_indexes; m++)
                    {
                        AVStream *s = avContext->streams[p->stream_index[m]];
                        /* Nicht auf width > 0 pruefen: ohne avformat_find_stream_info
                         * (noprobe) ist die Bildgroesse beim Oeffnen bei manchen HLS-Streams
                         * noch 0. Dann fand keine Variante "hasVideo", best blieb NULL und es
                         * gewann stillschweigend die erste Variante (bei aufsteigend
                         * sortierten Playlists die kleinste). */
                        if (get_codecpar(s)->codec_type == AVMEDIA_TYPE_VIDEO &&
                            !(s->disposition & AV_DISPOSITION_ATTACHED_PIC))
                        {
                            hasVideo = 1;
                            break;
                        }
                    }
                    if (!hasVideo)
                        continue;

                    bw_entry = av_dict_get(p->metadata, "variant_bitrate", NULL, 0);
                    bandwidth = bw_entry ? strtoll(bw_entry->value, NULL, 10) : 0;

                    ffmpeg_printf(1, "cAVIdx[%d]: PROGRAM ID: %d, bandwidth [%"PRId64"]\n", cAVIdx, (int32_t)p->id, bandwidth);

                    if (best == NULL ||
                        (g_hls_quality_mode != 1 && bandwidth > best_bandwidth) ||
                        (g_hls_quality_mode == 1 && bandwidth < best_bandwidth))
                    {
                        best = p;
                        best_bandwidth = bandwidth;
                    }
                }

                if (best != NULL)
                {
                    stream_index = best->stream_index;
                    nb_stream_indexes = best->nb_stream_indexes;
                    ffmpeg_printf(1, "cAVIdx[%d]: select PROGRAM ID: %d (hls_quality_mode=%d, bandwidth=%"PRId64")\n",
                                  cAVIdx, (int32_t)best->id, g_hls_quality_mode, best_bandwidth);
                }
            }
            else
            {
                /* g_sel_program_id > 0 here (the smart bandwidth-based branch
                 * above handles every g_sel_program_id <= 0 case now, auto
                 * included) - an explicit caller-selected program always wins. */
                for (n = 0; n < avContext->nb_programs && (0 == nb_stream_indexes || stream_index == NULL); n++)
                {
                    AVProgram *p = avContext->programs[n];
                    if (p->nb_stream_indexes && g_sel_program_id == p->id)
                    {
                        stream_index = p->stream_index;
                        nb_stream_indexes = p->nb_stream_indexes;
                        ffmpeg_printf(1, "cAVIdx[%d]: select PROGRAM ID: %d\n", cAVIdx, (int32_t)p->id);
                        break;
                    }
                }
            }
        }

        /* DASH represents its adaptive bitrate variants as multiple VIDEO
         * streams within a single program (unlike HLS's per-variant
         * AVProgram grouping handled above), so this needs its own pass
         * over avContext->nb_streams rather than nb_programs. Reuses the
         * same g_hls_quality_mode setting/-Q flag as HLS above - one
         * quality preference covers every adaptive format, see plugin.py's
         * "HLS/DASH start quality" setup label. Mode 0 (auto, e.g. a
         * caller like archivCZSK/e2iplayer that never passes -Q) is
         * treated the same as mode 2 (highest), matching the HLS behavior.
         *
         * Hardware-decoder protection: this box's H.264 decoder is capped
         * at 1080p60 (Level 4.2) - 4K is only decodable via HEVC. A DASH
         * manifest offering a UHD H.264 representation must never be
         * selected, even under "highest quality", or the recording/
         * playback ends up with a valid but undecodable video track
         * (black screen, audio still plays). HEVC representations are not
         * resolution-capped here since UHD HEVC decode does work.
         *
         * Only the index is determined here - the actual discard flag is
         * set together with every other stream a few dozen lines below
         * (the per-stream loop starting at "int32_t n = 0;"), since that
         * loop's own "first video track wins" logic would otherwise
         * unconditionally overwrite whatever we set here. */
        int isDashCtx = (avContext->iformat && !strcmp(avContext->iformat->name, "dash"));
        int32_t dashBestVideoIdx = -1;
        if (isDashCtx)
        {
            int32_t n2;
            int64_t best_bandwidth = -1;
            int64_t best_res = -1;

            for (n2 = 0; n2 < avContext->nb_streams; n2++)
            {
                AVStream *st = avContext->streams[n2];
                AVCodecParameters *par = get_codecpar(st);
                AVDictionaryEntry *bw_entry;
                int64_t bandwidth;
                int64_t res;

                if (par->codec_type != AVMEDIA_TYPE_VIDEO || par->width <= 0 ||
                    (st->disposition & AV_DISPOSITION_ATTACHED_PIC))
                    continue;

                if (par->codec_id == AV_CODEC_ID_H264 && (par->width > 1920 || par->height > 1080))
                {
                    ffmpeg_printf(1, "cAVIdx[%d]: DASH stream %d (%dx%d H.264) exceeds hardware decoder limits, skipping\n",
                                  cAVIdx, n2, par->width, par->height);
                    continue;
                }

                bw_entry = av_dict_get(st->metadata, "variant_bitrate", NULL, 0);
                bandwidth = bw_entry ? strtoll(bw_entry->value, NULL, 10) : 0;
                res = (int64_t)par->width * par->height;

                if (dashBestVideoIdx < 0 ||
                    (g_hls_quality_mode != 1 && (bandwidth > best_bandwidth || (bandwidth == best_bandwidth && res > best_res))) ||
                    (g_hls_quality_mode == 1 && (bandwidth < best_bandwidth || (bandwidth == best_bandwidth && res < best_res))))
                {
                    dashBestVideoIdx = n2;
                    best_bandwidth = bandwidth;
                    best_res = res;
                }
            }

            if (dashBestVideoIdx >= 0)
            {
                ffmpeg_printf(1, "cAVIdx[%d]: DASH select video stream %d (hls_quality_mode=%d, bandwidth=%"PRId64", res=%"PRId64")\n",
                              cAVIdx, dashBestVideoIdx, g_hls_quality_mode, best_bandwidth, best_res);
            }
        }

        int hlsHasDefaultAudio = 0;
        if (g_hls_audio_default_only && avContext->iformat && !strcmp(avContext->iformat->name, "hls"))
        {
            int32_t chk;
            for (chk = 0; chk < avContext->nb_streams; chk++)
            {
                AVStream *s = avContext->streams[chk];
                if (get_codecpar(s)->codec_type != AVMEDIA_TYPE_AUDIO)
                    continue;
                if (nb_stream_indexes > 0 && stream_index != NULL)
                {
                    uint32_t m2 = 0;
                    int inProg = 0;
                    for (m2 = 0; m2 < nb_stream_indexes; m2++)
                    {
                        if ((uint32_t)chk == stream_index[m2]) { inProg = 1; break; }
                    }
                    if (!inProg)
                        continue;
                }
                if (s->disposition & AV_DISPOSITION_DEFAULT)
                {
                    hlsHasDefaultAudio = 1;
                    break;
                }
            }
        }

        int32_t n = 0;
        for (n = 0; n < avContext->nb_streams; n++)
        {
            Track_t track;
            AVStream *stream = avContext->streams[n];
            int32_t version = 0;
            char *encoding = NULL;

            if (nb_stream_indexes > 0 && stream_index != NULL)
            {
                uint32_t isStreamFromSelProg = 0;
                uint32_t m = 0;
                for (m = 0; m < nb_stream_indexes; m++)
                {
                    if (n == stream_index[m])
                    {
                        isStreamFromSelProg = 1;
                        break;
                    }
                }

                if (!isStreamFromSelProg) {
                    stream->discard = AVDISCARD_ALL;
                    ffmpeg_printf(1, "cAVIdx[%d]: add DISCARD flag to  stream index[%d]\n", cAVIdx, stream->index);
                    continue; // skip this stream
                }
            }

            if (hlsHasDefaultAudio &&
                get_codecpar(stream)->codec_type == AVMEDIA_TYPE_AUDIO &&
                !(stream->disposition & AV_DISPOSITION_DEFAULT))
            {
                stream->discard = AVDISCARD_ALL;
                ffmpeg_printf(1, "cAVIdx[%d]: hls_audio_default_only: discard non-default audio stream index[%d]\n", cAVIdx, stream->index);
                continue; // skip non-default HLS audio rendition
            }

            if (isDashCtx &&
                get_codecpar(stream)->codec_type == AVMEDIA_TYPE_VIDEO &&
                n != dashBestVideoIdx)
            {
                stream->discard = AVDISCARD_ALL;
                ffmpeg_printf(1, "cAVIdx[%d]: DASH: discard non-selected video stream index[%d]\n", cAVIdx, stream->index);
                continue; // skip every DASH video representation except the one chosen above
            }

            encoding = Codec2Encoding((int32_t)get_codecpar(stream)->codec_id, (int32_t)get_codecpar(stream)->codec_type, \
                                      (uint8_t *)get_codecpar(stream)->extradata, \
                                      (int)get_codecpar(stream)->extradata_size, \
                                      (int)get_codecpar(stream)->profile, &version);
            
            if(encoding != NULL && !strncmp(encoding, "A_IPCM", 6) && insert_pcm_as_lpcm)
            {
                encoding = "A_LPCM";
            }

            if (encoding != NULL)
            {
               ffmpeg_printf(1, "%d. encoding = %s - version %d\n", n, encoding, version);
            }

            if (!stream->id)
            {
                stream->id = n;
            }

            /* some values in track are unset and therefor copyTrack segfaults.
             * so set it by default to NULL!
             */
            memset(&track, 0, sizeof(track));
            track.AVIdx = cAVIdx;

            switch (get_codecpar(stream)->codec_type)
            {
            case AVMEDIA_TYPE_VIDEO:
                if (stream->disposition & AV_DISPOSITION_ATTACHED_PIC)
                {
                    stream->discard = AVDISCARD_ALL;
                    break;
                }
                ffmpeg_printf(10, "CODEC_TYPE_VIDEO %d\n", get_codecpar(stream)->codec_type);
                // do not discard any stream from second context
                stream->discard = 0 == cAVIdx ? AVDISCARD_ALL : AVDISCARD_DEFAULT; /* by default we discard all video streams */
                if (encoding != NULL) 
                {
                    track.type           = eTypeES;
                    track.version        = version;

                    track.width          = get_codecpar(stream)->width;
                    track.height         = get_codecpar(stream)->height;
                    
                    /* We will return here PAR (Pixel Aspect Ratio) client need to calculate DAR(Display Aspect Ratio)
                     * example: PAR 64:45 DAR 16:9
                     *          Resolution 720x576
                     * Display aspect ratio = (720*64)/(576*45) = 16/9
                     * 0:1 is the value for invalid/unset aspect ratio -> https://trac.ffmpeg.org/ticket/3798
                     */
                    track.aspect_ratio_num = stream->sample_aspect_ratio.num;
                    track.aspect_ratio_den = stream->sample_aspect_ratio.den;
                    if (0 == track.aspect_ratio_num  || 0 == track.aspect_ratio_den)
                    {
                        track.aspect_ratio_num = get_codecpar(stream)->sample_aspect_ratio.num;
                        track.aspect_ratio_den = get_codecpar(stream)->sample_aspect_ratio.den;
                    }

                    track.extraData      = get_codecpar(stream)->extradata;
                    track.extraSize      = get_codecpar(stream)->extradata_size;

                    track.aacbuf         = 0;
                    track.have_aacheader = -1;
                    
                    AVRational rateRational = get_frame_rate(stream);
                    if (rateRational.den!=0)
                    {
                        track.frame_rate = (uint32_t)(1000 * (int64_t)(rateRational.num) / (int64_t)(rateRational.den));
                    }
                    
                    /* fixme: revise this */
                    if (track.frame_rate < 23970)
                    {
                        track.TimeScale = 1001;
                    }
                    else
                    {
                        track.TimeScale = 1000;
                    }
                    
                    ffmpeg_printf(10, "bit_rate       [%"PRId64"]\n", get_codecpar(stream)->bit_rate);
                    ffmpeg_printf(10, "time_base.den  [%d]\n", stream->time_base.den);
                    ffmpeg_printf(10, "time_base.num  [%d]\n", stream->time_base.num);
                    ffmpeg_printf(10, "width          [%d]\n", get_codecpar(stream)->width);
                    ffmpeg_printf(10, "height         [%d]\n", get_codecpar(stream)->height);
                    ffmpeg_printf(10, "frame_rate num [%d]\n", rateRational.num);
                    ffmpeg_printf(10, "frame_rate den [%d]\n", rateRational.den);

                    ffmpeg_printf(10, "frame_rate     [%u]\n", track.frame_rate);
                    ffmpeg_printf(10, "TimeScale      [%d]\n", track.TimeScale);

                    track.Name      = "und";
                    track.Encoding  = encoding;
                    track.stream    = stream;
                    track.Id        = ((AVStream *) (track.stream))->id;

                    track.duration = (int64_t)av_rescale(stream->duration, (int64_t)stream->time_base.num * 1000, stream->time_base.den);
                    if(stream->duration == AV_NOPTS_VALUE || 0 == strncmp(avContext->iformat->name, "dash", 4))
                    {
                        ffmpeg_printf(10, "Stream has no duration so we take the duration from context\n");
                        /* Ist auch avContext->duration unbekannt (echte Live-Streams ohne
                         * jede Laengenangabe, z.B. eine reine Webcam-URL), ist das selbst
                         * AV_NOPTS_VALUE (INT64_MIN). Ohne diese Absicherung wird daraus
                         * durch die Division ein riesiger, aber nicht mehr als ungueltig
                         * erkennbarer negativer Wert (in container_ffmpeg_get_length()
                         * nochmal durch 1000 geteilt), der als PLAYBACK_LENGTH an
                         * serviceapp/Enigma2 durchgereicht wird -- dort blieb dadurch
                         * die Zeitanzeige trotz laufender Wiedergabe auf 0:00 stehen. */
                        track.duration = (AV_NOPTS_VALUE == avContext->duration) ? 0 : (int64_t) avContext->duration / 1000;
                    }
                    
                    if (context->manager->video)
                    {
                        if (get_codecpar(stream)->codec_id == AV_CODEC_ID_MPEG4)
                        {
                            track.avCodecCtx = wrapped_avcodec_get_context(cAVIdx, stream);
                        }
                        ffmpeg_printf(1, "cAVIdx[%d]: MANAGER_ADD track VIDEO\n", cAVIdx);
                        if( context->manager->video->Command(context, MANAGER_ADD, &track) < 0) 
                        {
                            /* konfetti: fixme: is this a reason to return with error? */
                            ffmpeg_err("failed to add track %d\n", n);
                        }
                        else
                        {
                            if (addedVideoTracksCount == 0) /* at now we can handle only first video track */
                            {
                                stream->discard = AVDISCARD_DEFAULT;
                            }
                            addedVideoTracksCount += 1;
                        }
                    }
                }
                else 
                {
                    ffmpeg_err("codec type video but codec unknown %d\n", get_codecpar(stream)->codec_id);
                }
                break;
            case AVMEDIA_TYPE_AUDIO:
                ffmpeg_printf(10, "CODEC_TYPE_AUDIO %d\n",get_codecpar(stream)->codec_type);
                // do not discard any stream from second context
                stream->discard = 0 == cAVIdx ? AVDISCARD_ALL : AVDISCARD_DEFAULT;
                if (encoding != NULL)
                {
                    AVDictionaryEntry *lang;
                    track.type = eTypeES;

                    lang = av_dict_get(stream->metadata, "language", NULL, 0);

                    track.Name = lang ? lang->value : "und";

                    /* Mehrere Tonspuren mit identischem Sprachcode (z.B. ARD-DASH-Replay:
                     * drei mal "de" ohne Role/Label im Manifest) waeren in der Auswahl
                     * nicht unterscheidbar. Nur nummerieren, keine Bedeutung raten. */
                    char audioNameBuf[48];
                    {
                        unsigned int same = 0, ordinal = 0, m;
                        for (m = 0; m < avContext->nb_streams; m++)
                        {
                            AVStream *o = avContext->streams[m];
                            if (get_codecpar(o)->codec_type != AVMEDIA_TYPE_AUDIO)
                                continue;
                            AVDictionaryEntry *ol = av_dict_get(o->metadata, "language", NULL, 0);
                            if (strcmp(ol ? ol->value : "und", track.Name) != 0)
                                continue;
                            same++;
                            if (o == stream)
                                ordinal = same;
                        }
                        if (same > 1 && ordinal > 0)
                        {
                            snprintf(audioNameBuf, sizeof(audioNameBuf), "%s [%u]", track.Name, ordinal);
                            track.Name = audioNameBuf;
                        }
                    }

                    ffmpeg_printf(10, "Language %s\n", track.Name);

                    track.Encoding       = encoding;
                    track.stream         = stream;
                    track.Id             = ((AVStream *) (track.stream))->id;
#if HAVE_CH_LAYOUT
                    track.channels       = get_codecpar(stream)->ch_layout.nb_channels;
#else
                    track.channels       = get_codecpar(stream)->channels;
#endif
                    /* Echter Quell-Codec, unabhaengig von einer evtl.
                     * Software-Decode-Entscheidung weiter oben in
                     * Codec2Encoding() (die "encoding" dann auf "A_IPCM"
                     * ueberschreibt). avcodec_get_name() liefert statischen
                     * Speicher, kein strdup()/free() noetig. */
                    track.source_codec   = avcodec_get_name(get_codecpar(stream)->codec_id);
                    track.aacbuf         = 0;
                    track.have_aacheader = -1;

                    track.duration       = (int64_t)av_rescale(stream->duration, (int64_t)stream->time_base.num * 1000, stream->time_base.den);
                    if(stream->duration == AV_NOPTS_VALUE) 
                    {
                        ffmpeg_printf(10, "Stream has no duration so we take the duration from context\n");
                        track.duration = (AV_NOPTS_VALUE == avContext->duration) ? 0 : (int64_t) avContext->duration / 1000;
                    }
                    
                    if (AudioTranscoderSetupTrack(&track, cAVIdx, stream, encoding, !initial ? currAudioTrack : NULL))
                    {
                        ffmpeg_printf(10, " Handle transcode = %d\n", track.transcode);
                    }
                    else if(!strncmp(encoding, "A_IPCM", 6) || !strncmp(encoding, "A_LPCM", 6))
                    {
                        track.inject_as_pcm = 1;

                        /* container_ffmpeg_update_tracks() wird nicht nur einmal beim
                         * Start aufgerufen, sondern bei JEDER GUI-Trackabfrage erneut
                         * (MANAGER_LIST -> hier mit initial=0), z.B. durch
                         * getCurrentTrack/getNumberOfTracks. ManagerAdd() kopiert das
                         * Ergebnis dann per freeTrack()+copyTrack() in die AKTIVE, vom
                         * Demux-Thread gerade benutzte Track_t-Struktur. Ein erneutes
                         * avcodec_open2() hier tauscht den Decoder-Kontext also mitten
                         * im laufenden Stream aus, ohne den Downstream-Resampler-
                         * Zustand (swr/decoded_frame in FFMPEGThread) zurueckzusetzen
                         * - das fuehrt zu Tonaussetzern/Async, voellig unabhaengig von
                         * Ad-Splices. Ist bereits ein Track mit derselben Id aktiv,
                         * dessen Decoder-Kontext wiederverwenden statt neu zu oeffnen. */
                        if (!initial && currAudioTrack && currAudioTrack->Id == track.Id && currAudioTrack->avCodecCtx)
                        {
                            track.avCodecCtx = currAudioTrack->avCodecCtx;
                        }
                        else
                        {
                            track.avCodecCtx = wrapped_avcodec_get_context(cAVIdx, stream);
                            if (track.avCodecCtx)
                            {
                                ffmpeg_printf(10, " Handle inject_as_pcm = %d\n", track.inject_as_pcm);

                                const AVCodec *codec = avcodec_find_decoder(get_codecpar(stream)->codec_id);

                                int errorCode = avcodec_open2(track.avCodecCtx, codec, NULL);
                                if(codec != NULL && !errorCode)
                                {
                                   ffmpeg_printf(10, "AVCODEC__INIT__SUCCESS\n");
                                }
                                else
                                {
                                   ffmpeg_printf(10, "AVCODEC__INIT__FAILED error[%d]\n", errorCode);
                                }

                                if (g_verbose_logging)
                                {
                                    FILE *arlog = fopen("/tmp/exteplayer3_audio_reinit.log", "a");
                                    if (arlog)
                                    {
                                        uint8_t *ed = get_codecpar(stream)->extradata;
                                        int edsize = get_codecpar(stream)->extradata_size;
#if HAVE_CH_LAYOUT
                                        int32_t logChannels2 = get_codecpar(stream)->ch_layout.nb_channels;
#else
                                        int32_t logChannels2 = get_codecpar(stream)->channels;
#endif
                                        fprintf(arlog,
                                            "%ld AUDIO_INITIAL_OPEN codec=%s codecId=%d sampleRate=%d channels=%d "
                                            "profile=%d extradataSize=%d extradataHead=%02x%02x%02x%02x errorCode=%d initial=%d\n",
                                            (long)time(NULL),
                                            codec ? codec->name : "-",
                                            (int32_t)get_codecpar(stream)->codec_id,
                                            get_codecpar(stream)->sample_rate,
                                            logChannels2,
                                            get_codecpar(stream)->profile,
                                            edsize,
                                            edsize > 0 ? ed[0] : 0,
                                            edsize > 1 ? ed[1] : 0,
                                            edsize > 2 ? ed[2] : 0,
                                            edsize > 3 ? ed[3] : 0,
                                            errorCode, initial);
                                        fclose(arlog);
                                    }
                                }
                            }
                        }
                    }
                    else if(!strncmp(encoding, "A_PCM", 5))
                    {
                        track.inject_raw_pcm = 1;
                    }
                    else if (get_codecpar(stream)->codec_id == AV_CODEC_ID_AAC_LATM)
                    {
                        const char marker[] = "LATM";
                        track.aacbuflen = sizeof(marker)/sizeof(char);
                        track.aacbuf = malloc(track.aacbuflen);
                        memcpy(track.aacbuf, marker, track.aacbuflen);
                        
                        ffmpeg_printf(10, "AV_CODEC_ID_AAC_LATM no extradata ACC header should be available in each frame\n");
                        track.have_aacheader = 1;
                    }
                    else if(!strncmp(encoding, "A_AAC_LATM", 10))
                    {
                        ffmpeg_printf(10, "AV_CODEC_ID_AAC_LATM extradata will be used in aac writter\n");
                    }
                    else if (get_codecpar(stream)->codec_id == AV_CODEC_ID_AAC)
                    {
                        if( 0 == strncmp(avContext->iformat->name, "mpegts", 6) || 
                            0 == strncmp(avContext->iformat->name, "hls,", 4) )
                        {
                            const char marker[] = "ADTS";
                            track.aacbuflen = sizeof(marker)/sizeof(char);
                            track.aacbuf = malloc(track.aacbuflen);
                            memcpy(track.aacbuf, marker, track.aacbuflen);
                            
                            ffmpeg_printf(10, "AV_CODEC_ID_AAC no extradata ACC header should be available in each frame\n");
                            track.have_aacheader = 1;
                        }
                        else
                        {
                            ffmpeg_printf(10, "Create AAC ExtraData\n");
                            ffmpeg_printf(10, "get_codecpar(stream)->extradata_size %d\n", get_codecpar(stream)->extradata_size);
                            //Hexdump(get_codecpar(stream)->extradata, get_codecpar(stream)->extradata_size);

                            /*  extradata:
                                13 10 56 e5 9d 48 00 (anderen cops)
                                object_type: 00010 2 = LC
                                sample_rate: 011 0 6 = 24000
                                chan_config: 0010 2 = Stereo
                                000 0
                                1010110 111 = 0x2b7
                                00101 = SBR
                                1
                                0011 = 48000
                                101 01001000 = 0x548
                                ps = 0
                                0000000
                            */

                            int32_t object_type = 2; // LC
                            int32_t sample_index = aac_get_sample_rate_index(get_codecpar(stream)->sample_rate);
#if HAVE_CH_LAYOUT
                            int32_t chan_config = get_chan_config(get_codecpar(stream)->ch_layout.nb_channels);
#else
                            int32_t chan_config = get_chan_config(get_codecpar(stream)->channels);
#endif
                            ffmpeg_printf(1,"aac object_type %d\n", object_type);
                            ffmpeg_printf(1,"aac sample_index %d\n", sample_index);
                            ffmpeg_printf(1,"aac chan_config %d\n", chan_config);
                            
                            int off = -1;
                            if (get_codecpar(stream)->extradata_size >= 2)
                            {
                                MPEG4AudioConfig m4ac;
                                off = avpriv_mpeg4audio_get_config(&m4ac, get_codecpar(stream)->extradata, get_codecpar(stream)->extradata_size * 8, 1);
                                if (off >= 0)
                                {
                                    object_type  = m4ac.object_type;
                                    sample_index = m4ac.sampling_index;
                                    if (sample_index == 0x0f)
                                    {
                                        sample_index = aac_get_sample_rate_index(m4ac.sample_rate);
                                    }
                                    chan_config  = m4ac.chan_config;
                                }
                            }
                            
                            ffmpeg_printf(1,"aac object_type %d\n", object_type);
                            ffmpeg_printf(1,"aac sample_index %d\n", sample_index);
                            ffmpeg_printf(1,"aac chan_config %d\n", chan_config);

                            if (off >= 0 && chan_config == 0) { // channel config must be send in the inband PCE
                                track.aacbuf = malloc(AAC_HEADER_LENGTH + MAX_PCE_SIZE);

                                GetBitContext gb;
                                PutBitContext pb;
                                init_put_bits(&pb, track.aacbuf + AAC_HEADER_LENGTH, MAX_PCE_SIZE);
                                init_get_bits8(&gb, get_codecpar(stream)->extradata, get_codecpar(stream)->extradata_size);
                                skip_bits_long(&gb, off + 3);

                                put_bits(&pb, 3, 5); //ID_PCE
                                track.aacbuflen = AAC_HEADER_LENGTH + (avpriv_copy_pce_data(&pb, &gb) + 3) / 8;
                                flush_put_bits(&pb);
                            }
                            else {
                                track.aacbuflen = AAC_HEADER_LENGTH;
                                track.aacbuf = malloc(AAC_HEADER_LENGTH+1);
                            }

                            // https://wiki.multimedia.cx/index.php/ADTS
                            object_type -= 1; //ADTS - profile, the MPEG-4 Audio Object Type minus 1

                            track.aacbuf[0] = 0xFF;
                            track.aacbuf[1] = 0xF1;
                            //track.aacbuf[1] |=0x8;
                            track.aacbuf[2] = ((object_type & 0x03) << 6)  | (sample_index << 2) | ((chan_config >> 2) & 0x01);
                            track.aacbuf[3] = (chan_config & 0x03) << 6;
                            //track.aacbuf[3]|= 0x10;
                            track.aacbuf[4] = 0x00;
                            track.aacbuf[5] = 0x1F;
                            track.aacbuf[6] = 0xFC;

                            //printf("AAC_HEADER -> ");
                            //Hexdump(track.aacbuf,7);
                            track.have_aacheader = 1;
                        }
                        /*
                        else
                        {
                            ffmpeg_err("AV_CODEC_ID_AAC extradata not available\n");
                        }
                        */

                    }
#ifdef __sh__
                    else if(get_codecpar(stream)->codec_id == AV_CODEC_ID_WMAV1
                        || get_codecpar(stream)->codec_id == AV_CODEC_ID_WMAV2
                        || get_codecpar(stream)->codec_id == AV_CODEC_ID_WMAPRO
                        || get_codecpar(stream)->codec_id == AV_CODEC_ID_WMALOSSLESS) //if (get_codecpar(stream)->extradata_size > 0)
                    {
                        ffmpeg_printf(10,"Create WMA ExtraData\n");

                        // type_specific_data
                        uint16_t codec_id = 0;
                        switch(get_codecpar(stream)->codec_id)
                        {
                            //TODO: What code for lossless ?
                            case AV_CODEC_ID_WMALOSSLESS:
                                codec_id = 0x163; // WMA_LOSSLESS
                                break;
                            case AV_CODEC_ID_WMAPRO:
                                codec_id = 0x162; // WMA_VERSION_9_PRO
                                break;
                            case AV_CODEC_ID_WMAV2:
                                codec_id = 0x161; // WMA_VERSION_2_9
                                break;
                            case AV_CODEC_ID_WMAV1:
                            default:
                                codec_id = 0x160; // WMA_VERSION_1
                                break;
                        }
                        
                        track.aacbuflen = 104 + get_codecpar(stream)->extradata_size;
                        track.aacbuf = malloc(track.aacbuflen);
                        memset (track.aacbuf, 0, track.aacbuflen);
                        
                        uint8_t ASF_Stream_Properties_Object[16] =
                        {0x91,0x07,0xDC,0xB7,0xB7,0xA9,0xCF,0x11,0x8E,0xE6,0x00,0xC0,0x0C,0x20,0x53,0x65};
                        
                        memcpy(track.aacbuf + 0, ASF_Stream_Properties_Object, 16); // ASF_Stream_Properties_Object
                        memcpy(track.aacbuf + 16, &track.aacbuflen, 4); //FrameDateLength

                        uint32_t sizehi = 0;
                        memcpy(track.aacbuf + 20, &sizehi, 4); // sizehi (not used)

                        uint8_t ASF_Audio_Media[16] =
                        {0x40,0x9E,0x69,0xF8,0x4D,0x5B,0xCF,0x11,0xA8,0xFD,0x00,0x80,0x5F,0x5C,0x44,0x2B};
                        
                        memcpy(track.aacbuf + 24, ASF_Audio_Media, 16); //ASF_Audio_Media

                        uint8_t ASF_Audio_Spread[16] =
                        {0x50,0xCD,0xC3,0xBF,0x8F,0x61,0xCF,0x11,0x8B,0xB2,0x00,0xAA,0x00,0xB4,0xE2,0x20};
                        
                        memcpy(track.aacbuf + 40, ASF_Audio_Spread, 16); //ASF_Audio_Spread

                        memset(track.aacbuf + 56, 0, 4); // time_offset (not used)
                        memset(track.aacbuf + 60, 0, 4); // time_offset_hi (not used)

                        uint8_t type_specific_data_length = 18 + get_codecpar(stream)->extradata_size;
                        memcpy(track.aacbuf + 64, &type_specific_data_length, 4); //type_specific_data_length

                        uint8_t error_correction_data_length = 8;
                        memcpy(track.aacbuf + 68, &error_correction_data_length, 4); //error_correction_data_length

                        uint16_t flags = 1; // stream_number
                        memcpy(track.aacbuf + 72, &flags, 2); //flags

                        uint32_t reserved = 0;
                        memcpy(track.aacbuf + 74, &reserved, 4); // reserved

                        memcpy(track.aacbuf + 78, &codec_id, 2); //codec_id

                        uint16_t number_of_channels = get_codecpar(stream)->channels;
                        memcpy(track.aacbuf + 80, &number_of_channels, 2); //number_of_channels

                        uint32_t samples_per_second = get_codecpar(stream)->sample_rate;
                        ffmpeg_printf(1, "samples_per_second = %d\n", samples_per_second);
                        memcpy(track.aacbuf + 82, &samples_per_second, 4); //samples_per_second

                        uint32_t average_number_of_bytes_per_second = get_codecpar(stream)->bit_rate / 8;
                        ffmpeg_printf(1, "average_number_of_bytes_per_second = %d\n", average_number_of_bytes_per_second);
                        memcpy(track.aacbuf + 86, &average_number_of_bytes_per_second, 4); //average_number_of_bytes_per_second

                        uint16_t block_alignment = get_codecpar(stream)->block_align;
                        ffmpeg_printf(1, "block_alignment = %d\n", block_alignment);
                        memcpy(track.aacbuf + 90, &block_alignment, 2); //block_alignment

#if (LIBAVFORMAT_VERSION_MAJOR > 57) || ((LIBAVFORMAT_VERSION_MAJOR == 57) && (LIBAVFORMAT_VERSION_MINOR > 32))
                        enum AVSampleFormat sample_fmt = get_codecpar(stream)->format;
#else
                        enum AVSampleFormat sample_fmt = get_codecpar(stream)->sample_fmt;
#endif
                        uint16_t bits_per_sample = sample_fmt>=0 ? (sample_fmt+1)*8 : 8;
                        ffmpeg_printf(1, "bits_per_sample = %d (%d)\n", bits_per_sample, sample_fmt);
                        memcpy(track.aacbuf + 92, &bits_per_sample, 2); //bits_per_sample

                        memcpy(track.aacbuf + 94, &get_codecpar(stream)->extradata_size, 2); //bits_per_sample

                        memcpy(track.aacbuf + 96, get_codecpar(stream)->extradata, get_codecpar(stream)->extradata_size);

                        ffmpeg_printf(1, "aacbuf:\n");
                        track.have_aacheader = 1;
                    }
#endif
                    if (context->manager->audio)
                    {
                        ffmpeg_printf(1, "cAVIdx[%d]: MANAGER_ADD track AUDIO\n", cAVIdx);
                        if (context->manager->audio->Command(context, MANAGER_ADD, &track) < 0) 
                        {
                            /* konfetti: fixme: is this a reason to return with error? */
                            ffmpeg_err("failed to add track %d\n", n);
                            free(track.aacbuf);
                            track.aacbuf = NULL;
                        }
                    }
                }
                else //encoding != NULL
                {
                    ffmpeg_err("codec type audio but codec unknown %d\n", get_codecpar(stream)->codec_id);
                }
                break;
            case AVMEDIA_TYPE_SUBTITLE:
            {
                if (get_codecpar(stream)->codec_id != AV_CODEC_ID_SSA &&
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(55, 3, 100)
                    get_codecpar(stream)->codec_id != AV_CODEC_ID_ASS &&
#endif
                    get_codecpar(stream)->codec_id != AV_CODEC_ID_SUBRIP && 
                    get_codecpar(stream)->codec_id != AV_CODEC_ID_TEXT &&
                    get_codecpar(stream)->codec_id != AV_CODEC_ID_SRT &&
                    get_codecpar(stream)->codec_id != AV_CODEC_ID_WEBVTT &&
                    get_codecpar(stream)->codec_id != AV_CODEC_ID_MOV_TEXT &&
                    ((get_codecpar(stream)->codec_id != AV_CODEC_ID_HDMV_PGS_SUBTITLE &&
                      get_codecpar(stream)->codec_id != AV_CODEC_ID_DVB_SUBTITLE &&
                      get_codecpar(stream)->codec_id != AV_CODEC_ID_XSUB) ||
                     !GetGraphicSubPath() || !GetGraphicSubPath()[0]))
                {
                    ffmpeg_printf(10, "subtitle with not supported codec codec_id[%u]\n", (uint32_t)get_codecpar(stream)->codec_id);
                }
                else if (initial && context->manager->subtitle)
                {
                    AVDictionaryEntry *lang = NULL;
                    AVDictionaryEntry *title = NULL;
                    int is_forced = 0;
                    char forced_name[64];
                    char combined_name[128];
                    memset(&track, 0, sizeof(track));

                    ffmpeg_printf(10, "CODEC_TYPE_SUBTITLE %d\n", get_codecpar(stream)->codec_type);

                    lang = av_dict_get(stream->metadata, "language", NULL, 0);
                    title = av_dict_get(stream->metadata, "title", NULL, 0);

                    /* "Forced" Untertitelspuren (nur Einblendung bei
                     * fremdsprachigen Passagen, z.B. VLCs "German (Forced)")
                     * werden von FFmpeg entweder per AV_DISPOSITION_FORCED
                     * markiert (HLS FORCED=YES, DASH Role forced_subtitle)
                     * oder tragen das Wort "forced" im title-Tag. Ohne diese
                     * Auswertung bekommen zwei deutsche Spuren (volle
                     * Untertitel + Forced) denselben Namen "ger" und sind im
                     * Menue nicht unterscheidbar. */
                    is_forced = (stream->disposition & AV_DISPOSITION_FORCED) ? 1 : 0;
                    if (!is_forced && title && title->value && str_contains_case_insensitive(title->value, "forced"))
                    {
                        is_forced = 1;
                    }

                    /* Ein Title-Tag wie bloss "Forced" oder "SDH" sagt fuer
                     * sich allein nichts ueber die Sprache und ist von
                     * gleichnamigen Spuren anderer Sprachen nicht zu
                     * unterscheiden (realer Fall: 3 MKV-Spuren mit
                     * title=Forced in ger/spa, 3 mit title=SDH in
                     * ger/eng/spa, live beobachtet).
                     * exteplayer3 reicht pro Spur nur dieses eine Namensfeld
                     * an serviceapp weiter (JSON "n"), das dort 1:1 als
                     * language_code fuer den automatischen Forced-Abgleich
                     * (getCachedSubtitle(), serviceapp.cpp) weiterverwendet
                     * wird - ohne Sprachangabe im Namen schlaegt der
                     * ger/deu-Abgleich fehl, selbst wenn is_forced korrekt
                     * gesetzt ist. Daher Sprache voranstellen, wenn der
                     * Title sie nicht ohnehin schon enthaelt. */
                    if (title && title->value && title->value[0] != '\0' && is_renderable_in_skin_font(title->value)
                            && lang && lang->value && lang->value[0] != '\0' && strcmp(lang->value, "und") != 0
                            && !str_contains_case_insensitive(title->value, lang->value))
                    {
                        snprintf(combined_name, sizeof(combined_name), "%s (%s)", lang->value, title->value);
                        track.Name = combined_name;
                    }
                    else if (title && title->value && title->value[0] != '\0' && is_renderable_in_skin_font(title->value))
                    {
                        track.Name = title->value;
                    }
                    else if (is_forced)
                    {
                        snprintf(forced_name, sizeof(forced_name), "%s (Forced)", lang ? lang->value : "und");
                        track.Name = forced_name;
                    }
                    else
                    {
                        track.Name = lang ? lang->value : "und";
                    }
                    track.is_forced = is_forced;
                    ffmpeg_printf(10, "Language %s\n", track.Name);

                    track.Encoding       = encoding;
                    track.stream         = stream;
                    track.Id             = ((AVStream *) (track.stream))->id;
                    track.duration       = (int64_t)av_rescale(stream->duration, (int64_t)stream->time_base.num * 1000, stream->time_base.den);
                    
                    if(stream->duration == AV_NOPTS_VALUE) 
                    {
                        ffmpeg_printf(10, "Stream has no duration so we take the duration from context\n");
                        track.duration = (AV_NOPTS_VALUE == avContext->duration) ? 0 : (int64_t) avContext->duration / 1000;
                    }

                    ffmpeg_printf(1, "subtitle codec %d\n", get_codecpar(stream)->codec_id);
                    ffmpeg_printf(1, "subtitle width %d\n", get_codecpar(stream)->width);
                    ffmpeg_printf(1, "subtitle height %d\n", get_codecpar(stream)->height);
                    ffmpeg_printf(1, "subtitle stream %p\n", stream);

                    ffmpeg_printf(10, "FOUND SUBTITLE %s\n", track.Name);

                    /* Anders als Video/Audio bekommt hier bisher NIE eine Untertitelspur
                     * discard=AVDISCARD_ALL, auch wenn sie nie ausgewaehlt wird. Bei DASH
                     * haelt dash_read_packet() eine registrierte, aber leere/nie gelesene
                     * Spur (cur_timestamp bleibt bei 0) dadurch dauerhaft fuer "kleinsten
                     * Zeitstempel" und liest nur noch sie, bis sie an der Live-Kante
                     * haengenbleibt - Video/Audio verhungern komplett. Erst beim expliziten
                     * Auswaehlen (container_ffmpeg_switch_subtitle) wird die gewaehlte
                     * Spur wieder auf DEFAULT gesetzt. */
                    stream->discard = AVDISCARD_ALL;

                    if (context->manager->subtitle->Command(context, MANAGER_ADD, &track) < 0)
                    {
                        ffmpeg_err("failed to add subtitle track %d\n", n);
                    }
                }
                break;
            }
            case AVMEDIA_TYPE_UNKNOWN:
            case AVMEDIA_TYPE_DATA:
            case AVMEDIA_TYPE_ATTACHMENT:
            case AVMEDIA_TYPE_NB:
            default:
                if (get_codecpar(stream)->codec_id == AV_CODEC_ID_NONE)
                {
                    /* Noch nicht klassifiziert (private/proprietaere MPEG-TS
                     * stream_type-Codes im Bereich 0x80-0xFF, wie sie manche
                     * Live-Streams bei Werbe-Segmenten verwenden) - NICHT
                     * verwerfen, damit FFmpegs eigener Auto-Erkennungs-
                     * mechanismus (mpegts.c:1219, request_probe beim naechsten
                     * PES-Paket) ueberhaupt eine Chance bekommt zu laufen.
                     * mpegts.c:1187 ueberspringt Pakete mit
                     * discard==AVDISCARD_ALL VOR der request_probe-Zuweisung -
                     * sofortiges Verwerfen hat die eingebaute Bitstream-
                     * Erkennung bisher strukturell verhindert. */
                }
                else
                {
                    stream->discard = AVDISCARD_ALL;
                    ffmpeg_err("not handled or unknown codec_type %d\n", get_codecpar(stream)->codec_type);
                }
             break;
            }
        } /* for */
    
    }
    
    if (context->manager->audio)
    {
        Track_t *Tracks = NULL;
        int32_t TrackCount = 0;
        int32_t selTrackIdx = -1;
        
        context->manager->audio->Command(context, MANAGER_REF_LIST, &Tracks);
        context->manager->audio->Command(context, MANAGER_REF_LIST_SIZE, &TrackCount);
        if (Tracks && TrackCount)
        {
            int32_t i;
            for (i=0; i < TrackCount; ++i)
            {
                if (Tracks[i].pending || Tracks[i].Id < 0)
                    continue;
                
                if (selTrackIdx == -1)
                    selTrackIdx = i;
                    
                if (currAudioTrack && currAudioTrack->Id == Tracks[i].Id)
                {
                    selTrackIdx = i;
                    break;
                }
            }

            if (!currAudioTrack)
            {
                selTrackIdx = select_dash_audio(Tracks, TrackCount, selTrackIdx);
            }

            if (selTrackIdx > -1)
            {
                ((AVStream*)Tracks[selTrackIdx].stream)->discard = AVDISCARD_DEFAULT;
                if (!currAudioTrack || currAudioTrack->Id != Tracks[selTrackIdx].Id )
                {
                    context->manager->audio->Command(context, MANAGER_SET, &Tracks[selTrackIdx].Id);
                }
            }
        }
    }
    
    releaseMutex(__FILE__, __FUNCTION__,__LINE__);
    return cERR_CONTAINER_FFMPEG_NO_ERROR;
}

static int32_t container_ffmpeg_play(Context_t *context)
{
    int32_t error = 0;
    int32_t ret = 0;
    pthread_attr_t attr;

    ffmpeg_printf(10, "\n");

    if ( context && context->playback && context->playback->isPlaying ) 
    {
        ffmpeg_printf(10, "is Playing\n");
    }
    else 
    {
        ffmpeg_printf(10, "is NOT Playing\n");
    }

    if (PlayThreadRunning() == 0)
    {
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);

        /* schon vor dem eigentlichen Thread setzen: er loescht es selbst bei
         * seinem Ende */
        PlayThreadSetRunning(1);
        if((error = pthread_create(&PlayThread, &attr, (void *)&FFMPEGThread, context)) != 0)
        {
            ffmpeg_printf(10, "Error creating thread, error:%d:%s\n", error,strerror(error));

            PlayThreadSetRunning(0);
            ret = cERR_CONTAINER_FFMPEG_ERR;
        }
        else
        {
            ffmpeg_printf(10, "Created thread\n");
        }
    }
    else 
    {
        ffmpeg_printf(10, "A thread already exists!\n");
        ret = cERR_CONTAINER_FFMPEG_ERR;
    }

    ffmpeg_printf(10, "exiting with value %d\n", ret);
    return ret;
}

static int32_t container_ffmpeg_stop(Context_t *context) 
{
    int32_t ret = cERR_CONTAINER_FFMPEG_NO_ERROR;
    int32_t wait_time = 10; // we give 1s to close otherwise we will force close

    RAW_DEBUG_LOG("[exteplayer3] container_ffmpeg_stop: enter, hasPlayThreadStarted=%d\n", PlayThreadRunning());

    if (!isContainerRunning)
    {
        ffmpeg_err("Container not running\n");
        return cERR_CONTAINER_FFMPEG_ERR;
    }
    
    if (context->playback)
    {
        context->playback->isPlaying = 0;
    }

    int32_t wait_iterations = 200; // 200 * 5ms = 1000ms

    while ( (PlayThreadRunning() != 0) && (--wait_iterations) > 0 )
    {
        RAW_DEBUG_LOG("[exteplayer3] container_ffmpeg_stop: waiting for play thread, wait_iterations=%d\n", wait_iterations);
        usleep(5000); // 5ms
    }

    if (wait_iterations == 0) 
    {
        /* force close */
        RAW_DEBUG_LOG("[exteplayer3] container_ffmpeg_stop: Timeout waiting for play thread!\n");
        ret = cERR_CONTAINER_FFMPEG_ERR;
        /* to speed up close - we are in separate process for the moment this process will 
         * be closed and whole resources will be free by the system  
         */ 
        return ret;
    }
    else
    {
        RAW_DEBUG_LOG("[exteplayer3] container_ffmpeg_stop: play thread terminated cleanly\n");
    }

    if (g_pcm_audio_export_fd >= 0)
    {
        /* Sauberes EOF fuer einen etwaigen Leser bei regulaerem Stream-Ende,
         * statt dass er das erst beim Prozessende implizit sieht. */
        close(g_pcm_audio_export_fd);
        g_pcm_audio_export_fd = -1;
        g_pcm_audio_export_last_open_attempt_us = 0;
    }

    PlayThreadSetRunning(0);
    terminating = 1;

    getMutex_wr(__FILE__, __FUNCTION__,__LINE__);
    
    free_all_stored_avcodec_context();
    
    uint32_t i = 0;
    for(i=0; i<IPTV_AV_CONTEXT_MAX_NUM; i+=1)
    {
        if(NULL != avContextTab[i])
        {
            if(0 != use_custom_io[i])
            {
                /*
                 * Free custom IO independently to avoid segfault/bus error 
                 * avformat_close_input do not expect custom io, so it try
                 * to release incorrectly
                 */
                av_freep(&(avContextTab[i]->pb->buffer));
                av_freep(&(avContextTab[i]->pb));
                use_custom_io[i] = 0;

                if (NULL != custom_io_tab[i])
                {
                    if (NULL != custom_io_tab[i]->pFile)
                        fclose(custom_io_tab[i]->pFile);
                    if (NULL != custom_io_tab[i]->pMoovFile)
                        fclose(custom_io_tab[i]->pMoovFile);
                    free(custom_io_tab[i]);
                    custom_io_tab[i] = NULL;
                }
            }
            avformat_close_input(&avContextTab[i]);
            avContextTab[i] = NULL;
        }
        else
        {
            break;
        }
    }

    if(g_avio_opts != NULL)
    {
        av_dict_free(&g_avio_opts);
    }

    cover_cleanup();

    isContainerRunning = 0;
    chapters_free();
    context->playback->isDash = 0;
    avformat_network_deinit();
    ffmpeg_buf_free();

    releaseMutex(__FILE__, __FUNCTION__,__LINE__);

    ffmpeg_printf(10, "ret %d\n", ret);
    return ret;
}

static int32_t container_ffmpeg_seek_bytes(off_t pos) 
{
    int32_t flag = AVSEEK_FLAG_BYTE;
    off_t current_pos = avio_tell(avContextTab[0]->pb);

    ffmpeg_printf(20, "seeking to position %"PRId64" (bytes)\n", pos);

    if (current_pos > pos)
    {
        flag |= AVSEEK_FLAG_BACKWARD;
    }

    if (avformat_seek_file(avContextTab[0], -1, INT64_MIN, pos, INT64_MAX, flag) < 0)
    {
        ffmpeg_err( "Error seeking\n");
        return cERR_CONTAINER_FFMPEG_ERR;
    }

    ffmpeg_printf(30, "current_pos after seek %"PRId64"\n", avio_tell(avContextTab[0]->pb));

    return cERR_CONTAINER_FFMPEG_NO_ERROR;
}

#ifdef HAVE_KEYFRAME_TRICK
/* Start, change or end the trick play: *arg is the speed, 0 ends it and
 * returns the stream PTS of the last keyframe to go on from. */
static int32_t container_ffmpeg_trick(Context_t *context, int64_t *arg)
{
    int32_t speed = (int32_t)*arg;
    unsigned long long screen = 0;
    Track_t *videoTrack = NULL;
    int64_t nowUs;

    if (speed)
    {
        context->manager->video->Command(context, MANAGER_GET_TRACK, &videoTrack);
        /* the MPEG-4 part 2 and FLV converters write frames of their own */
        if (!videoTrack || videoTrack->AVIdx != 0 || !videoTrack->stream ||
            get_codecpar(videoTrack->stream)->codec_id == AV_CODEC_ID_MPEG4 ||
            get_codecpar(videoTrack->stream)->codec_id == AV_CODEC_ID_FLV1)
        {
            ffmpeg_err("trick: no video track it can wind\n");
            return cERR_CONTAINER_FFMPEG_ERR;
        }
        /* a live input has no keyframes ahead or behind to seek to */
        if (!trickSpeed && (context->playback->isTSLiveMode || !avContextTab[0] ||
                            avContextTab[0]->duration == AV_NOPTS_VALUE || avContextTab[0]->duration <= 0))
        {
            ffmpeg_err("trick: an input without a length is not wound\n");
            return cERR_CONTAINER_FFMPEG_ERR;
        }
        /* a server that sends data from before the range: see trick_landing() */
        if (trickUnwindable)
        {
            ffmpeg_err("trick: the server of this input does not send the ranges asked for, it is not wound\n");
            return cERR_CONTAINER_FFMPEG_ERR;
        }
        if (context->output->Command(context, OUTPUT_PTS, &screen) < 0 || !screen)
        {
            if (!trickSpeed)
            {
                ffmpeg_err("trick: no picture on screen yet\n");
                return cERR_CONTAINER_FFMPEG_ERR;
            }
            screen = (unsigned long long)trickOutPts;
        }
    }
    else if (trickSpeed)
    {
        /* the end: the keyframe on screen, which can be a step behind the
         * last one read */
        context->output->Command(context, OUTPUT_PTS, &screen);
    }

    __atomic_add_fetch(&trickCmdWaiting, 1, __ATOMIC_SEQ_CST);
    getMutex_wr(__FILE__, __FUNCTION__,__LINE__);
    __atomic_sub_fetch(&trickCmdWaiting, 1, __ATOMIC_SEQ_CST);
    nowUs = av_gettime_relative();
    if (speed)
    {
        int64_t out = (int64_t)(screen & 0x1FFFFFFFFULL);
        int64_t pos = -1;
        int nextMiss = 0;

        if (trickSpeed)
        {
            int64_t shownPos = -1;
            int64_t shownPosPts = INVALID_PTS_VALUE;
            int64_t shownPts = trick_shown_key(out, &shownPos, &shownPosPts);
            int sameDir = (trickSpeed > 0) == (speed > 0);
            int keepAhead = sameDir && trickKeyPts != INVALID_PTS_VALUE &&
                            (speed > 0 ? trickKeyPts > shownPts : trickKeyPts < shownPts);
            if (keepAhead)
            {
                /* Bereits geladener Keyframe in gleicher Spulrichtung behalten,
                 * samt passender Byte-Position fuer Byte-Seek und trick_shown_reset(). */
                trickAnchorPts = trickKeyPts;
                pos = trickKeyPos;
                nextMiss = trickMiss;
                if (abs(speed) >= abs(trickSpeed) * 2 && nextMiss > 0)
                    nextMiss--;
            }
            else
            {
                trickAnchorPts = trickKeyPts = shownPts;
                pos = shownPos;
                trickKeyPosPts = shownPosPts;
            }
        }
        else
        {
            trickAnchorPts = trickKeyPts = out;
            trickKeyPosPts = INVALID_PTS_VALUE;
            pos = read_key_find(out, &trickKeyPosPts);
            trickHttp = trick_http_input(avContextTab[0]);
            trickUseBytes = trickHttp && trick_bytes_ok(avContextTab[0]);
        }
        trickBasePts = trickOutPts = out;
        trickKeyPos = pos;
        trick_shown_reset(trickAnchorPts, pos, trickKeyPosPts);
        /* what is queued plays in real time, or at the old speed */
        context->output->Command(context, OUTPUT_CLEAR, NULL);
        trickSpeed = speed;
        trickStartUs = nowUs;
        trickDueUs = 0;
        trickMiss = nextMiss;
        trickMissRun = 0;
        trickFirst = true;
        trickStep = true;
        trickSought = false;
        trickCheckUs = AV_NOPTS_VALUE;
        trickHold = false;
    }
    else
    {
        *arg = trickSpeed ? trick_shown_key((int64_t)(screen & 0x1FFFFFFFFULL), NULL, NULL) : INVALID_PTS_VALUE;
        trickSpeed = 0;
        trickStep = false;
        trickSought = false;
        trickCheckUs = AV_NOPTS_VALUE;
        /* the seek to the picture on screen comes next */
        trickHold = *arg != INVALID_PTS_VALUE;
        trickHoldUs = nowUs + 2000000LL;
    }
    releaseMutex(__FILE__, __FUNCTION__,__LINE__);
    ffmpeg_printf(10, "trick: speed %d from %"PRId64" (screen %llu)\n", speed,
                  speed ? trickAnchorPts : *arg, screen);
    return cERR_CONTAINER_FFMPEG_NO_ERROR;
}

static int32_t container_ffmpeg_trick_pts(int64_t *pts)
{
    if (!trickSpeed)
    {
        return cERR_CONTAINER_FFMPEG_ERR;
    }
    int64_t key = trick_shown_key(*pts & 0x1FFFFFFFFLL, NULL, NULL);
    *pts = key < 0 ? 0 : key;
    return cERR_CONTAINER_FFMPEG_NO_ERROR;
}
#endif

static int32_t container_ffmpeg_seek_us(Context_t *context, int64_t offset_us, uint8_t absolute, bool after)
{
    Track_t *videoTrack = NULL;
    Track_t *audioTrack = NULL;
    Track_t *current = NULL;
    /* Muss auf Funktionsebene (nicht im folgenden if-Block) stehen und VOR
     * jeder Verrechnung ausgewertet werden: ein relativer 0-Sekunden-Seek
     * ist der interne Flush bei Ton-/Untertitelspurwechsel (siehe
     * g_is_zero_seek weiter unten), kein echter Zeitsprung. */
    bool is_relative_zero = (!absolute && offset_us == 0);
    int64_t target_us = offset_us;

    if (!absolute)
    {
        ffmpeg_printf(10, "seeking %"PRId64" us\n", offset_us);

        int64_t length = 0;

        context->playback->Command(context, PLAYBACK_LENGTH, (void*)&length);

        int64_t currPts = -1;
        int ret = context->playback->Command(context, PLAYBACK_PTS, &currPts);
        if (ret != 0)
        {
            ffmpeg_err("fail to get current PTS\n");
            return cERR_CONTAINER_FFMPEG_ERR;
        }
        int64_t cur_sec = currPts / 90000;

        /* 
         * - 0s relative seek is used when switching subtitle or audio tracks to properly flush/reload queues
         * - in some types of live streams this can result in hang or seek behind the end of the stream
         * - try to detect such streams - mostly they have incorrect (negative) length or current position is behind the end
         * - in these cases just ignore seek command
         */

        if (is_relative_zero && cur_sec > length)
        {
            ffmpeg_err("sec = 0 ignoring\n");
            return cERR_CONTAINER_FFMPEG_ERR;
        }

        target_us = cur_sec * AV_TIME_BASE + offset_us;
    }
    
    ffmpeg_printf(10, "goto %"PRId64" us\n", target_us);
    if (target_us < 0)
    {
        target_us = 0;
    }
    
    context->manager->video->Command(context, MANAGER_GET_TRACK, &videoTrack);
    context->manager->audio->Command(context, MANAGER_GET_TRACK, &audioTrack);

    if (videoTrack != NULL)
    {
        current = videoTrack;
    }
    else if (audioTrack != NULL)
    {
        current = audioTrack;
    }
    else
    {
        ffmpeg_err( "no track available to seek\n");
        return cERR_CONTAINER_FFMPEG_ERR;
    }

    if (!context->playback || !context->playback->isPlaying)
    {
        return cERR_CONTAINER_FFMPEG_NO_ERROR;
    }

    getSeekMutex();
    g_seek_target_seconds = target_us;
    g_is_zero_seek = is_relative_zero;
    g_seek_after = after;
    g_do_seek_target_seconds = true;
    g_stamp = (void *)(uintptr_t)PlaybackStampGet(context);
    releaseSeekMutex();

    return cERR_CONTAINER_FFMPEG_NO_ERROR;
}

static int32_t container_ffmpeg_seek(Context_t *context, int64_t sec, uint8_t absolute)
{
    if (sec > INT64_MAX / AV_TIME_BASE || sec < INT64_MIN / AV_TIME_BASE)
    {
        ffmpeg_err("seek target is out of range\n");
        return cERR_CONTAINER_FFMPEG_ERR;
    }
    return container_ffmpeg_seek_us(context, sec * AV_TIME_BASE, absolute, false);
}

static int32_t container_ffmpeg_seek_ms(Context_t *context, int64_t ms, bool after)
{
    if (ms > INT64_MAX / 1000 || ms < INT64_MIN / 1000)
    {
        ffmpeg_err("seek target is out of range\n");
        return cERR_CONTAINER_FFMPEG_ERR;
    }
    return container_ffmpeg_seek_us(context, ms * 1000, 1, after);
}

static int32_t container_ffmpeg_get_length(Context_t *context, int64_t *length) 
{
    ffmpeg_printf(50, "\n");
    Track_t * videoTrack = NULL;
    Track_t * audioTrack = NULL;
    Track_t * current = NULL;

    if (length == NULL) 
    {
        ffmpeg_err( "null pointer passed\n");
        return cERR_CONTAINER_FFMPEG_ERR;
    }

    context->container->selectedContainer->Command(context, CONTAINER_UPDATE_DURATION, NULL);
    context->manager->video->Command(context, MANAGER_GET_TRACK, &videoTrack);
    context->manager->audio->Command(context, MANAGER_GET_TRACK, &audioTrack);

    if (videoTrack != NULL)
    {
        current = videoTrack;
    }
    else if (audioTrack != NULL)
    {
        current = audioTrack;
    }
    
    *length = 0;

    if (current != NULL)
    {
        /* current->duration <= 0 statt nur == 0: Bei manchen echten Live-
         * Streams ohne jede Laengenangabe (z.B. reine Webcam-URLs) kann die
         * Dauer-Berechnung weiter oben (av_rescale bzw. avContext->duration)
         * je nach Eingabewerten einen negativen Ueberlauf statt exakt 0
         * ergeben. Eine negative "Laenge" ist fuer einen echten Stream nie
         * plausibel und wurde bisher unveraendert als PLAYBACK_LENGTH an
         * serviceapp/Enigma2 durchgereicht - dort blieb die Zeitanzeige trotz
         * laufender Wiedergabe auf 0:00 stehen, weil Enigma2 mit dem Wert
         * nichts anfangen konnte. */
        if (current->duration <= 0)
        {
            return cERR_CONTAINER_FFMPEG_ERR;
        }
        else
        {
            *length = current->duration / 1000;
        }
    }
    else 
    {
        if (avContextTab[0] != NULL)
        {
            *length = avContextTab[0]->duration / 1000;
        } 
        else
        {
           ffmpeg_err( "no Track not context ->no problem :D\n");
           return cERR_CONTAINER_FFMPEG_ERR;
        }
    }

    return cERR_CONTAINER_FFMPEG_NO_ERROR;
}

static int32_t container_ffmpeg_switch_audio(Context_t *context, int32_t *arg)
{
    ffmpeg_printf(10, "track %d\n", *arg);
    getMutex_wr(__FILE__, __FUNCTION__,__LINE__);
    if (context->manager->audio)
    {
        Track_t *Tracks = NULL;
        int32_t TrackCount = 0;
        
        context->manager->audio->Command(context, MANAGER_REF_LIST, &Tracks);
        context->manager->audio->Command(context, MANAGER_REF_LIST_SIZE, &TrackCount);
        if (Tracks && TrackCount)
        {
            int32_t i;
            for (i=0; i < TrackCount; ++i)
            {
                // do not discard any stream from second context
                if (Tracks[i].AVIdx == 0) {
                    ((AVStream*)Tracks[i].stream)->discard = Tracks[i].Id == *arg ? AVDISCARD_DEFAULT : AVDISCARD_ALL;
                }
            }
        }
    }
    releaseMutex(__FILE__, __FUNCTION__,__LINE__);
    
    /* Bei Live-DASH lehnt der Demuxer jeden Seek ab (ENOSYS), PLAYBACK_SEEK leert aber
     * trotzdem die Hardware-Puffer und setzt die gelernten PTS zurueck - Bildruckler
     * und A/V-Versatz. Der Demuxer oeffnet die neue Tonspur selbst nach (discard). */
    int isDashLive = avContextTab[0] != NULL && avContextTab[0]->iformat != NULL &&
                     !strcmp(avContextTab[0]->iformat->name, "dash") &&
                     (avContextTab[0]->duration == AV_NOPTS_VALUE || avContextTab[0]->duration <= 0);
    if (isDashLive)
    {
        g_audioSwitchInheritOffset = 1;
        restart_audio_resampling = 1;
        /* Puffer leeren (wie PlaybackSeek), damit die neue Spur nicht erst nach dem
         * gesamten Videopuffer hoerbar wird - aber ohne Demuxer-Seek und ohne die
         * gelernten PTS zu verwerfen. */
        if (context->playback->isPlaying && !context->playback->isForwarding &&
            !context->playback->BackWard && !context->playback->SlowMotion &&
            !context->playback->isPaused)
        {
            context->playback->isSeeking = 1;
            PlaybackStampNew(context);
            context->output->Command(context, OUTPUT_CLEAR, NULL);
            getSeekMutex();
            g_seek_target_seconds = 0;
            g_seek_flush_only = true;
            g_do_seek_target_seconds = true;
            g_stamp = (void *)(uintptr_t)PlaybackStampGet(context);
            releaseSeekMutex();
            context->playback->isSeeking = 0;
        }
        return cERR_CONTAINER_FFMPEG_NO_ERROR;
    }

    /* Hellmaster1024: nothing to do here!*/
    int64_t sec = 0;
    context->playback->Command(context, PLAYBACK_SEEK, (void*)&sec);
    return cERR_CONTAINER_FFMPEG_NO_ERROR;
}

static int32_t container_ffmpeg_switch_subtitle(Context_t *context, int32_t *arg)
{
    ffmpeg_printf(10, "track %d\n", *arg);

    /* Gewaehlte Spur auf DEFAULT, alle anderen auf ALL - siehe Kommentar bei der
     * Registrierung oben (AVMEDIA_TYPE_SUBTITLE). Ohne das bleibt eine nie
     * ausgewaehlte, leere Untertitelspur bei DASH dauerhaft aktiv und kann Video/
     * Audio aushungern. */
    if (context->manager->subtitle)
    {
        Track_t *Tracks = NULL;
        int32_t TrackCount = 0;

        context->manager->subtitle->Command(context, MANAGER_REF_LIST, &Tracks);
        context->manager->subtitle->Command(context, MANAGER_REF_LIST_SIZE, &TrackCount);
        if (Tracks && TrackCount)
        {
            int32_t i;
            for (i = 0; i < TrackCount; ++i)
            {
                if (Tracks[i].stream)
                {
                    ((AVStream*)Tracks[i].stream)->discard = Tracks[i].Id == *arg ? AVDISCARD_DEFAULT : AVDISCARD_ALL;
                }
            }
        }
    }

    /* Flush nur beim tatsaechlichen Einschalten einer Spur noetig (siehe Kommentar
     * unten): subtitles frame was already read and ignored, we seek to force ffmpeg
     * to read once again the same data but now we will not ignore subtitle frame.
     * Beim reinen Abschalten (*arg == -1) gibt es nichts nachzuholen - der Seek
     * wuerde nur einen unnoetigen kurzen Ruckler bei Bild/Ton verursachen. */
    if (*arg > -1)
    {
        int64_t sec = 0;
        context->playback->Command(context, PLAYBACK_SEEK, (void*)&sec);
    }
    return cERR_CONTAINER_FFMPEG_NO_ERROR;
}

/* konfetti comment: I dont like the mechanism of overwriting
 * the pointer in infostring. This lead in most cases to
 * user errors, like it is in the current version (libeplayer2 <-->e2->servicemp3.cpp)
 * From e2 there is passed a tag=strdup here and we overwrite this
 * strdupped tag. This lead to dangling pointers which are never freed!
 * I do not free the string here because this is the wrong way. The mechanism
 * should be changed, or e2 should pass it in a different way...
 */
static int32_t container_ffmpeg_get_info(Context_t* context, char ** infoString)
{
    Track_t *videoTrack = NULL;
    Track_t *audioTrack = NULL;
    char     *meta = NULL;

    ffmpeg_printf(20, ">\n");

    if (avContextTab[0] != NULL)
    {
        if ((infoString == NULL) || (*infoString == NULL))
        {
            ffmpeg_err("infostring NULL\n");
            return cERR_CONTAINER_FFMPEG_ERR;
        }

        ffmpeg_printf(20, "%s\n", *infoString);

        context->manager->video->Command(context, MANAGER_GET_TRACK, &videoTrack);
        context->manager->audio->Command(context, MANAGER_GET_TRACK, &audioTrack);

        if ((meta = searchMeta(avContextTab[0]->metadata, *infoString)) == NULL)
        {
            if (audioTrack != NULL)
            {
                AVStream* stream = audioTrack->stream;
                meta = searchMeta(stream->metadata, *infoString);
            }

            if ((meta == NULL) && (videoTrack != NULL))
            {
                AVStream* stream = videoTrack->stream;
                meta = searchMeta(stream->metadata, *infoString);
            }
        }

        if (meta != NULL)
        {
            *infoString = strdup(meta);
        }
        else
        {
            ffmpeg_printf(1, "no metadata found for \"%s\"\n", *infoString);
            *infoString = strdup("not found");
        }
    } 
    else
    {
        ffmpeg_err("avContext NULL\n");
        return cERR_CONTAINER_FFMPEG_ERR;
    }

    return cERR_CONTAINER_FFMPEG_NO_ERROR;
}


static int32_t container_ffmpeg_update_duration(Context_t *context)
{
    if (terminating)
    {
        return cERR_CONTAINER_FFMPEG_NO_ERROR;
    }

    getMutex(__FILE__, __FUNCTION__,__LINE__);
    ffmpeg_printf(10, "Updating durations\n");

    uint32_t cAVIdx = 0;
    for(cAVIdx=0; cAVIdx<IPTV_AV_CONTEXT_MAX_NUM; cAVIdx+=1)
    {
        if(NULL == avContextTab[cAVIdx])
        {
            break;
        }

        ffmpeg_printf(10, "Updating duration for context #%u\n", cAVIdx);
        AVFormatContext *avContext = avContextTab[cAVIdx];

        int32_t n;

        for (n = 0; n < avContext->nb_streams; n++)
        {
            ffmpeg_printf(10, "Updating duration for stream #%d\n", n);
            Track_t *track = NULL;
            AVStream *stream = avContext->streams[n];

            /* some values in track are unset and therefor copyTrack segfaults.
             * so set it by default to NULL!
             */

            switch (get_codecpar(stream)->codec_type)
            {
                case AVMEDIA_TYPE_VIDEO:
                {
                    if (stream->disposition & AV_DISPOSITION_ATTACHED_PIC)
                    {
                        break;
                    }
                    ffmpeg_printf(10, "Requesting video track\n");
                    context->manager->video->Command(context, MANAGER_GET_TRACK, &track);

                    if( track )
                    {
                        ffmpeg_printf(10, "Old duration: %"PRId64"\n", track->duration);

                        track->duration = (int64_t)av_rescale(stream->duration, (int64_t)stream->time_base.num * 1000, stream->time_base.den);
                        if(stream->duration == AV_NOPTS_VALUE || 0 == strncmp(avContext->iformat->name, "dash", 4))
                        {
                            ffmpeg_printf(10, "Stream has no duration so we take the duration from context\n");
                            track->duration = (int64_t) avContext->duration / 1000;
                        }

                        ffmpeg_printf(10, "New duration: %"PRId64"\n", track->duration);
                    }
                    else
                    {
                        ffmpeg_printf(10, "Video track not found\n");
                    }
                }
                break;

                case AVMEDIA_TYPE_AUDIO:
                {
                    context->manager->audio->Command(context, MANAGER_GET_TRACK, &track);

                    if( track )
                    {
                        ffmpeg_printf(10, "Old duration: %"PRId64"\n", track->duration);

                        track->duration = (int64_t)av_rescale(stream->duration, (int64_t)stream->time_base.num * 1000, stream->time_base.den);

                        if(stream->duration == AV_NOPTS_VALUE)
                        {
                            ffmpeg_printf(10, "Stream has no duration so we take the duration from context\n");
                            track->duration = (int64_t) avContext->duration / 1000;
                        }

                        ffmpeg_printf(10, "New duration: %"PRId64"\n", track->duration);
                    }
                    else
                    {
                        ffmpeg_printf(10, "Audio track not found\n");
                    }
                }
                break;

                case AVMEDIA_TYPE_SUBTITLE:
                {
                    context->manager->subtitle->Command(context, MANAGER_GET_TRACK, &track);
                    if( track )
                    {
                        ffmpeg_printf(10, "Old duration: %"PRId64"\n", track->duration);

                        track->duration = (int64_t)av_rescale(stream->duration, (int64_t)stream->time_base.num * 1000, stream->time_base.den);

                        if(stream->duration == AV_NOPTS_VALUE)
                        {
                            ffmpeg_printf(10, "Stream has no duration so we take the duration from context\n");
                            track->duration = (int64_t) avContext->duration / 1000;
                        }

                        ffmpeg_printf(10, "New duration: %"PRId64"\n", track->duration);
                    }
                    else
                    {
                        ffmpeg_printf(10, "Subtitle track not found\n");
                    }

                    break;
                }
                break;
            }
        } /* for */
    }

    releaseMutex(__FILE__, __FUNCTION__,__LINE__);
    return cERR_CONTAINER_FFMPEG_NO_ERROR;
}

static int32_t Command(void  *_context, ContainerCmd_t command, void *argument)
{
    Context_t  *context = (Context_t*) _context;
    int ret = cERR_CONTAINER_FFMPEG_NO_ERROR;

    ffmpeg_printf(50, "Command %d\n", command);

    if(command != CONTAINER_SET_BUFFER_SEEK_TIME && 
       command != CONTAINER_SET_BUFFER_SIZE && 
       command != CONTAINER_GET_BUFFER_SIZE && 
       command != CONTAINER_GET_BUFFER_STATUS &&
       command != CONTAINER_STOP_BUFFER && 
       command != CONTAINER_INIT && !avContextTab[0])
    {
        return cERR_CONTAINER_FFMPEG_ERR;
    }
    
    
    switch(command)
    {
    case CONTAINER_INIT:
    {
        PlayFiles_t *playFilesNames = (PlayFiles_t *)argument;
        ret = container_ffmpeg_init(context, playFilesNames);
        break;
    }
    case CONTAINER_PLAY:  
    {
        ret = container_ffmpeg_play(context);
        break;
    }
    case CONTAINER_STOP:
    {
        ret = container_ffmpeg_stop(context);
        break;
    }
    case CONTAINER_SEEK: 
    {
        ret = container_ffmpeg_seek(context, (int64_t)*((int64_t*)argument), 0);
        break;
    }
    case CONTAINER_SEEK_ABS: 
    {
        ret = container_ffmpeg_seek(context, (int64_t)*((int64_t*)argument), -1);
        break;
    }
    case CONTAINER_SEEK_ABS_MS:
    {
        ret = container_ffmpeg_seek_ms(context, *((int64_t*)argument), false);
        break;
    }
    case CONTAINER_SEEK_ABS_MS_AFTER:
    {
        ret = container_ffmpeg_seek_ms(context, *((int64_t*)argument), true);
        break;
    }
#ifdef HAVE_KEYFRAME_TRICK
    case CONTAINER_TRICK:
    {
        ret = container_ffmpeg_trick(context, (int64_t *)argument);
        break;
    }
    case CONTAINER_TRICK_PTS:
    {
        ret = container_ffmpeg_trick_pts((int64_t *)argument);
        break;
    }
#endif
    case CONTAINER_LENGTH: 
    {
        int64_t length = 0;
        ret = container_ffmpeg_get_length(context, &length);
        *((int64_t*)argument) = (int64_t)length;
        break;
    }
    case CONTAINER_SWITCH_AUDIO: 
    {
        ret = container_ffmpeg_switch_audio(context, (int32_t*) argument);
        break;
    }
    case CONTAINER_SWITCH_SUBTITLE: 
    {
        ret = container_ffmpeg_switch_subtitle(context, (int32_t*) argument);
        break;
    }
    case CONTAINER_INFO:
    {
        ret = container_ffmpeg_get_info(context, (char **)argument);
        break;
    }
    case CONTAINER_STATUS:
    {
        *((int32_t*)argument) = PlayThreadRunning();
        break;
    }
    case CONTAINER_LAST_PTS:
    {
        *((int64_t*)argument) = latest_pts_read();
        break;
    }
    case CONTAINER_SET_BUFFER_SIZE:
    {
        ret = container_set_ffmpeg_buf_size((int32_t *) argument);
        break;
    }
    case CONTAINER_GET_BUFFER_SIZE:
    {
        int32_t size = 0;
        ret = container_get_ffmpeg_buf_size(&size);
        *((int32_t*)argument) = size;
        break;
    }   
    case CONTAINER_UPDATE_DURATION:
    {
        ret = container_ffmpeg_update_duration(context);
        break;
    }
    default:
        ffmpeg_err("ContainerCmd %d not supported!\n", command);
        ret = cERR_CONTAINER_FFMPEG_ERR;
        break;
    }

    ffmpeg_printf(50, "exiting with value %d\n", ret);
    return ret;
}

static char *FFMPEG_Capabilities[] = {"aac", "avi", "mkv", "mp4", "ts", "mov", "flv", "flac", "mp3", "mpg", "m2ts", "vob", "evo", "wmv","wma", "asf", "mp2", "m4v", "m4a", "fla", "divx", "dat", "mpeg", "trp", "mts", "vdr", "ogg", "wav", "wtv", "asx", "mvi", "png", "jpg", "jpeg", "ra", "ram", "rm", "3gp", "amr", "rmvb", "rm", "webm", "opus", "m3u8", "mpd",
                                     "ac3", "eac3", "ec3", "dts", "dtshd", "thd", "mlp", "mka", "m4b", "aif", "aiff", "ape", NULL };

Container_t FFMPEGContainer = {
    "FFMPEG",
    &Command,
    FFMPEG_Capabilities
};
