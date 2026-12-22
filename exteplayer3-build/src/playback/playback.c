/*
 * GPL
 * duckbox 2010
 */

/* ***************************** */
/* Includes                      */
/* ***************************** */

#include <stdlib.h>
#include <inttypes.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <netdb.h>
#include <sys/types.h>
#include <dirent.h>
#include <errno.h>
#include <poll.h>
#include <stdint.h>

#include "playback.h"
#include "debug.h"
#include "common.h"
#include "misc.h"

/* ***************************** */
/* Makros/Constants              */
/* ***************************** */
#define cERR_PLAYBACK_NO_ERROR      0
#define cERR_PLAYBACK_ERROR        -1

#define cMaxSpeed_ff   128 /* fixme: revise */
#define cMaxSpeed_fr   -320 /* fixme: revise */

#define MAX_PLAYBACK_DIE_NOW_CALLBACKS 10

/* ***************************** */
/* Varaibles                     */
/* ***************************** */

/* Monotone Mikrosekunden-Uhr, Zeitpunkt des letzten PLAYBACK_CONTINUE.
 * container_ffmpeg.c liest das per extern, um eine normale Nutzer-Pause von
 * einer echten Video-Luecke (z.B. nach einem Werbeblock ohne Videobild) zu
 * unterscheiden: der FFMPEGThread blockiert waehrend der Pause tief im
 * Kernel beim Schreiben an den Hardware-Puffer und kommt dadurch nicht
 * zuverlaessig zurueck zum eigenen Schleifenanfang, um ein Pause-Flag selbst
 * zu beobachten -- dieser Zeitstempel wird dagegen synchron und garantiert
 * von dem Thread gesetzt, der den PLAYBACK_CONTINUE-Befehl tatsaechlich
 * verarbeitet.
 *
 * av_gettime_relative() (libavutil) statt clock_gettime()/time(): playback.c
 * bindet bewusst kein FFmpeg ein, deshalb hier nur die reine Funktions-
 * signatur forward-deklariert -- linkt gegen dasselbe libavutil.so, das im
 * fertigen exteplayer3-Binary ohnehin schon vorhanden ist (container_ffmpeg.c
 * nutzt dieselbe Funktion). clock_gettime(CLOCK_MONOTONIC) scheitert beim
 * Linken gegen aeltere Box-glibc-Versionen an einem Time64-ABI-Problem
 * (undefined reference to __clock_gettime64), time(NULL) ist aus einem
 * verwandten Grund ebenfalls ungeeignet (siehe container_ffmpeg.c). */
extern int64_t av_gettime_relative(void);
int64_t g_lastPlaybackContinueMonoUs = 0;

/* ***************************** */
/* Prototypes                    */
/* ***************************** */
extern void set_pause_timeout(uint8_t pause);
static int32_t PlaybackTerminate(Context_t  *context);

/* Einmal von der ersten PlaybackDieNow(1) gesetzt, vom Stop aus main() oder
 * vom Ende des Play-Threads; die Callbacks (Wake-ups von Threads, die in
 * einem Poll warten) werden von den Output-Threads registriert, waehrend es
 * eventuell schon gesetzt ist. dieNow ist ein 32-Bit-Int mit Atomic-Zugriff,
 * __atomic_exchange entscheidet, welcher Aufrufer die Callbacks ausfuehrt.
 * Slots und dieNow sequentiell konsistent: ein vor dem Stop eingetragener
 * Callback wird von ihm aufgerufen, ein Thread der seinen erst spaeter
 * eintraegt sieht dieNow bei seiner naechsten PlaybackDieNow(0)-Abfrage
 * gesetzt (die jede Warteschleife vor dem Warten stellt). */
static int32_t dieNow = 0;
static PlaybackDieNowCallback playbackDieNowCallbacks[MAX_PLAYBACK_DIE_NOW_CALLBACKS] = {NULL};

/* ***************************** */
/* MISC Functions                */
/* ***************************** */
int8_t PlaybackDieNow(int8_t val)
{
    if(val && 0 == __atomic_exchange_n(&dieNow, 1, __ATOMIC_SEQ_CST))
    {
        uint32_t i = 0;
        while (i < MAX_PLAYBACK_DIE_NOW_CALLBACKS)
        {
            PlaybackDieNowCallback callback = __atomic_load_n(&playbackDieNowCallbacks[i], __ATOMIC_SEQ_CST);
            if (callback == NULL)
            {
                break;
            }
            callback();
            i += 1;
        }
    }
    return (int8_t)__atomic_load_n(&dieNow, __ATOMIC_SEQ_CST);
}

bool PlaybackDieNowRegisterCallback(PlaybackDieNowCallback callback)
{
    bool ret = false;
    if (callback)
    {
        uint32_t i = 0;
        while (i < MAX_PLAYBACK_DIE_NOW_CALLBACKS)
        {
            PlaybackDieNowCallback slot = __atomic_load_n(&playbackDieNowCallbacks[i], __ATOMIC_SEQ_CST);
            if (slot == callback)
            {
                ret = true;
                break;
            }

            if (slot == NULL)
            {
                /* ein anderer Thread kann den Slot gleichzeitig nehmen: dann
                 * wird derselbe Slot noch einmal angeschaut */
                if (__atomic_compare_exchange_n(&playbackDieNowCallbacks[i], &slot, callback, false,
                                                __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
                {
                    ret = true;
                    break;
                }
                continue;
            }
            i += 1;
        }
    }
    return ret;
}

/* context->playback->stamp war bisher ein void*, den PlaybackSeek() per
 * eigenem lokalen Zaehler und container_ffmpeg_switch_audio() per direkter
 * Pointer-Arithmetik unabhaengig voneinander erhoeht haben - beide potenziell
 * auf denselben Folgewert, wenn sich ein Seek und ein Audio-Switch abwechseln
 * (skyjet18 5462818). Ein gemeinsamer atomarer Zaehler schliesst das aus. */
static uint32_t stampCounter = 0;

uint32_t PlaybackStampGet(Context_t *context)
{
    return (uint32_t)(uintptr_t)__atomic_load_n(&context->playback->stamp, __ATOMIC_SEQ_CST);
}

void PlaybackStampSet(Context_t *context, uint32_t value)
{
    __atomic_store_n(&context->playback->stamp, (void *)(uintptr_t)value, __ATOMIC_SEQ_CST);
}

uint32_t PlaybackStampNew(Context_t *context)
{
    uint32_t newVal = __atomic_add_fetch(&stampCounter, 1, __ATOMIC_SEQ_CST);
    PlaybackStampSet(context, newVal);
    return newVal;
}

/* ***************************** */
/* Functions                     */
/* ***************************** */

static int PlaybackStop(Context_t  *context);

static int PlaybackOpen(Context_t  *context, PlayFiles_t *pFiles)
{
    if (context->playback->isPlaying)
    {
        PlaybackStop(context);
    }
    
    char *uri = pFiles->szFirstFile;
    
    playback_printf(10, "URI=%s\n", uri);

    if (context->playback->isPlaying)
    { // shouldn't happen
        playback_err("playback already running\n");
        return cERR_PLAYBACK_ERROR;
    }

    char * extension = NULL;
    char * old_uri = context->playback->uri;

    context->playback->uri = strdup(uri);
    if (old_uri != uri)
        free(old_uri);
    if (!context->playback->uri)
    {
        playback_err("cannot allocate the uri\n");
        return cERR_PLAYBACK_ERROR;
    }

    context->playback->isFile = 0;
    context->playback->isHttp = 0;

    if (!strncmp("file://", uri, 7) || !strncmp("myts://", uri, 7)) 
    {
        context->playback->isFile = 1;
        if (!strncmp("myts://", uri, 7)) 
        {
            memcpy(context->playback->uri, "file", 4);
            context->playback->noprobe = 1;
        } 
        else
        {
            context->playback->noprobe = 0;
        }

        extension = getExtension(context->playback->uri+7);
        if(!extension)
        {
            playback_err("Wrong extension (%s)\n", context->playback->uri+7);
            return cERR_PLAYBACK_ERROR;
        }
    } 
    else if (strstr(uri, "://")) 
    {
        context->playback->isHttp = 1;
        extension = "mp3";
        if (!strncmp("mms://", uri, 6)) 
        {
            // mms is in reality called rtsp, and ffmpeg expects this
            char * tUri = (char*)malloc(strlen(uri) + 2);
            strncpy(tUri+1, uri, strlen(uri)+1);
            strncpy(tUri, "rtsp", 4);
            free(context->playback->uri);
            context->playback->uri = tUri;
        }
    }
    else
    {
        playback_err("Unknown stream (%s)\n", uri);
        return cERR_PLAYBACK_ERROR;
    }

    pFiles->szFirstFile = context->playback->uri;
    if ((context->container->Command(context, CONTAINER_ADD, extension) < 0)
        ||  (!context->container->selectedContainer)
        ||  (context->container->selectedContainer->Command(context, CONTAINER_INIT, pFiles) < 0))
    {
        playback_err("CONTAINER_ADD failed\n");
        return cERR_PLAYBACK_ERROR;
    }

    playback_printf(10, "exiting with value 0\n");

    return cERR_PLAYBACK_NO_ERROR;
}

static int PlaybackClose(Context_t  *context) 
{
    int ret = cERR_PLAYBACK_NO_ERROR;

    playback_printf(10, "\n");

    if (context->container->Command(context, CONTAINER_DEL, NULL) < 0)
    {
        playback_err("container delete failed\n");
    }

    context->manager->audio->Command(context, MANAGER_DEL, NULL);
    context->manager->video->Command(context, MANAGER_DEL, NULL);

    context->playback->isPaused     = 0;
    context->playback->isPlaying    = 0;
    context->playback->isForwarding = 0;
    context->playback->BackWard     = 0;
    context->playback->SlowMotion   = 0;
    context->playback->Speed        = 0;
    if(context->playback->uri) 
    {
        free(context->playback->uri);
        context->playback->uri = NULL;
    }

    playback_printf(10, "exiting with value %d\n", ret);

    return ret;
}

static int PlaybackPlay(Context_t  *context) 
{
    pthread_attr_t attr;
    int ret = cERR_PLAYBACK_NO_ERROR;

    playback_printf(10, "\n");

    if (!context->playback->isPlaying) 
    {
        context->playback->AVSync = 1;
        context->output->Command(context, OUTPUT_AVSYNC, NULL);

        context->playback->isCreationPhase = 1;	// allows the created thread to go into wait mode
        ret = context->output->Command(context, OUTPUT_PLAY, NULL);

        if (ret != 0) 
        {
            playback_err("OUTPUT_PLAY failed!\n");
            playback_err("clearing isCreationPhase!\n");
            context->playback->isCreationPhase = 0;	// allow thread to go into next state
            context->playback->isPlaying       = 0;
            context->playback->isPaused        = 0;
            context->playback->isForwarding    = 0;
            context->playback->BackWard        = 0;
            context->playback->SlowMotion      = 0;
            context->playback->Speed           = 0;
            context->container->selectedContainer->Command(context, CONTAINER_STOP, NULL);
        }
        else 
        {
            context->playback->isPlaying    = 1;
            context->playback->isPaused     = 0;
            context->playback->isForwarding = 0;
            context->playback->BackWard     = 0;
            context->playback->SlowMotion   = 0;
            context->playback->Speed        = 1;

            playback_printf(10, "clearing isCreationPhase!\n");

            context->playback->isCreationPhase = 0;	// allow thread to go into next state

            ret = context->container->selectedContainer->Command(context, CONTAINER_PLAY, NULL);
            if (ret != 0) {
                playback_err("CONTAINER_PLAY failed!\n");
            }

        }
    }
    else
    {
        playback_err("playback already running\n");
        ret = cERR_PLAYBACK_ERROR;
    }

    playback_printf(10, "exiting with value %d\n", ret);

    return ret;
}

#ifdef HAVE_KEYFRAME_TRICK
static int32_t PlaybackContinue(Context_t  *context);
static int32_t PlaybackSeekCmd(Context_t *context, int64_t *pos, ContainerCmd_t containerCmd);

/* the stream PTS to play on from after the trick play */
static int64_t trickResumePts = INVALID_PTS_VALUE;

static void PlaybackTrickEnd(Context_t *context)
{
    int64_t pts = 0;

    if (context->container && context->container->selectedContainer &&
        context->container->selectedContainer->Command(context, CONTAINER_TRICK, &pts) == 0 &&
        pts != INVALID_PTS_VALUE)
    {
        trickResumePts = pts;
    }
    context->playback->isForwarding = 0;
    context->playback->BackWard     = 0;
    context->playback->Speed        = 1;
}

/* A seek while it winds, or while the picture stands after a trick play
 * that failed: the trick play ends as with c, at the picture on screen,
 * which a relative seek goes from; then the seek is done as any other. */
static void PlaybackTrickEndForSeek(Context_t *context)
{
    if (!context->playback->isPlaying || context->playback->isPaused ||
        !(context->playback->isForwarding || context->playback->BackWard))
    {
        return;
    }
    playback_printf(10, "seek while winding: the trick play ends\n");
    PlaybackTrickEnd(context);
    __atomic_store_n(&g_lastPlaybackContinueMonoUs, av_gettime_relative(), __ATOMIC_RELEASE);
    context->output->Command(context, OUTPUT_CONTINUE, NULL);
    context->playback->SlowMotion = 0;
}

/* Wind forwards (speed > 1) or backwards (speed < 0) on keyframes. */
static int32_t PlaybackTrick(Context_t *context, int32_t speed)
{
    int32_t ret = cERR_PLAYBACK_NO_ERROR;
    int64_t arg = speed;

    playback_printf(10, "speed %d\n", speed);

    if (speed == 0 || speed == 1)
    {
        return PlaybackContinue(context);
    }
    if (!context->playback->isPlaying || context->playback->isSeeking || context->playback->SlowMotion)
    {
        playback_err("trick play not possible\n");
        return cERR_PLAYBACK_ERROR;
    }
    if (context->container->selectedContainer->Command(context, CONTAINER_TRICK, &arg) != 0)
    {
        return cERR_PLAYBACK_ERROR;
    }
    if (context->playback->isPaused)
    {
        set_pause_timeout(0);
        __atomic_store_n(&g_lastPlaybackContinueMonoUs, av_gettime_relative(), __ATOMIC_RELEASE);
        context->output->Command(context, OUTPUT_CONTINUE, NULL);
        context->playback->isPaused = 0;
    }
    trickResumePts = INVALID_PTS_VALUE;
    context->playback->isForwarding = speed > 0;
    context->playback->BackWard     = speed < 0;
    context->playback->Speed        = speed;

    playback_printf(10, "exiting with value %d\n", ret);
    return ret;
}
#endif

static int PlaybackPause(Context_t  *context) 
{
    int ret = cERR_PLAYBACK_NO_ERROR;

    playback_printf(10, "\n");

    if (context->playback->isPlaying && !context->playback->isPaused) 
    {
#ifdef HAVE_KEYFRAME_TRICK
        /* the picture of the trick play stays, continue goes on from it */
        if (context->playback->isForwarding || context->playback->BackWard)
        {
            PlaybackTrickEnd(context);
        }
#endif
        set_pause_timeout(1);
        
        context->playback->isPaused     = 1;
        
        context->output->Command(context, OUTPUT_PAUSE, NULL);

        //context->playback->isPlaying  = 1;
        context->playback->isForwarding = 0;
        context->playback->BackWard     = 0;
        context->playback->SlowMotion   = 0;
        context->playback->Speed        = 1;
    }
    else
    {
        playback_err("playback not playing or already in pause mode\n");
        ret = cERR_PLAYBACK_ERROR;
    }

    playback_printf(10, "exiting with value %d\n", ret);
    return ret;
}

static int32_t PlaybackContinue(Context_t  *context) 
{
    int32_t ret = cERR_PLAYBACK_NO_ERROR;

    playback_printf(10, "\n");

    if (context->playback->isPlaying &&
       (context->playback->isPaused || context->playback->isForwarding || 
        context->playback->BackWard || context->playback->SlowMotion)) 
    {

        set_pause_timeout(0);

#ifdef HAVE_KEYFRAME_TRICK
        if (context->playback->isForwarding || context->playback->BackWard)
        {
            PlaybackTrickEnd(context);
        }
#endif

        /* Vor OUTPUT_CONTINUE setzen, nicht danach (live reproduziert):
         * OUTPUT_CONTINUE kann den FFMPEGThread auf einem
         * anderen Kern sofort aus dem blockierenden write() aufwachen lassen,
         * der dann in container_ffmpeg.c umgehend gapExplainedByPause prueft.
         * Stand dieser Wert zu diesem Zeitpunkt noch auf dem alten Stand,
         * wertet die Pruefung faelschlich als "nicht durch Pause erklaert"
         * und loest ein unnoetiges OUTPUT_CLEAR("video") aus -- sichtbar als
         * Vorwaertssprung beim Fortsetzen nach einer Pause. */
        __atomic_store_n(&g_lastPlaybackContinueMonoUs, av_gettime_relative(), __ATOMIC_RELEASE);

        context->output->Command(context, OUTPUT_CONTINUE, NULL);

        context->playback->isPaused     = 0;
        //context->playback->isPlaying  = 1;
        context->playback->isForwarding = 0;
        context->playback->BackWard     = 0;
        context->playback->SlowMotion   = 0;
        context->playback->Speed        = 1;

#ifdef HAVE_KEYFRAME_TRICK
        /* play on from the last picture of the trick play */
        if (trickResumePts != INVALID_PTS_VALUE)
        {
            /* to the ms of the picture, not to the whole second before it */
            int64_t ms = trickResumePts / 90;
            trickResumePts = INVALID_PTS_VALUE;
            PlaybackSeekCmd(context, &ms, CONTAINER_SEEK_ABS_MS);
        }
#endif
    }
    else
    {
        playback_err("continue not possible\n");
        ret = cERR_PLAYBACK_ERROR;
    }

    playback_printf(10, "exiting with value %d\n", ret);
    return ret;
}

static int32_t PlaybackStop(Context_t  *context) 
{
    int32_t ret = cERR_PLAYBACK_NO_ERROR;

    RAW_DEBUG_LOG( "[exteplayer3] PlaybackStop: enter\n");
    
    PlaybackDieNow(1);
    if (context && context->playback)
        PlaybackStampSet(context, (uint32_t)-1);

    if (context && context->playback && context->playback->isPlaying) 
    {
        context->playback->isPaused     = 0;
        context->playback->isPlaying    = 0;
        context->playback->isForwarding = 0;
        context->playback->BackWard     = 0;
        context->playback->SlowMotion   = 0;
        context->playback->Speed        = 0;

        RAW_DEBUG_LOG( "[exteplayer3] PlaybackStop: calling OUTPUT_STOP\n");
        context->output->Command(context, OUTPUT_STOP, NULL);
        RAW_DEBUG_LOG( "[exteplayer3] PlaybackStop: calling CONTAINER_STOP\n");
        context->container->selectedContainer->Command(context, CONTAINER_STOP, NULL);
        RAW_DEBUG_LOG( "[exteplayer3] PlaybackStop: CONTAINER_STOP done\n");
    }
    else
    {
        RAW_DEBUG_LOG( "[exteplayer3] PlaybackStop: stop not possible (already stopped or not playing)\n");
        ret = cERR_PLAYBACK_ERROR;
    }

    RAW_DEBUG_LOG( "[exteplayer3] PlaybackStop: done\n");

    playback_printf(10, "exiting with value %d\n", ret);
    return ret;
}

static int32_t PlaybackTerminate(Context_t  *context) 
{
    int32_t ret = cERR_PLAYBACK_NO_ERROR;

    playback_printf(20, "\n");
    
    PlaybackDieNow(1);

    if ( context && context->playback && context->playback->isPlaying ) 
    {
        //First Flush and than delete container, else e2 cant read length of file anymore

        if (context->output->Command(context, OUTPUT_FLUSH, NULL) < 0)
        {
            playback_err("failed to flush output.\n");
        }

        ret = context->container->selectedContainer->Command(context, CONTAINER_STOP, NULL);

        context->playback->isPaused     = 0;
        context->playback->isPlaying    = 0;
        context->playback->isForwarding = 0;
        context->playback->BackWard     = 0;
        context->playback->SlowMotion   = 0;
        context->playback->Speed        = 0;

    } 
    else
    {
        playback_err("%p %p %d\n", context, context ? context->playback : NULL,
                     context && context->playback ? context->playback->isPlaying : -1);

        /* fixme: konfetti: we should return an error here but this seems to be a condition which
         * can happen and is not a real error, which leads to a dead neutrino. should investigate
         * here later.
         */
    }

    playback_printf(20, "exiting with value %d\n", ret);
    return ret;
}

static int32_t PlaybackSeekCmd(Context_t *context, int64_t *pos, ContainerCmd_t containerCmd)
{
    int32_t ret = cERR_PLAYBACK_NO_ERROR;

    playback_printf(10, "pos: %"PRIu64"\n", *pos);

#ifdef HAVE_KEYFRAME_TRICK
    PlaybackTrickEndForSeek(context);
#endif
    if (context->playback->isPlaying && !context->playback->isForwarding && !context->playback->BackWard && !context->playback->SlowMotion && !context->playback->isPaused)
    {
        uint8_t wasSeeking = context->playback->isSeeking;
        uint32_t oldStamp = PlaybackStampGet(context);
        context->playback->isSeeking = 1;
        /* We changing current stamp, so all frames with old stamps will be skipped
         * Without this there could be situation when the ffmpeg thread is
         * in the av_read_frame(), so, even if we flushed data,  still
         * data from the old position were written.
         * Queue the container seek BEFORE OUTPUT_CLEAR so relative seeks capture
         * the PosBound-protected PTS before PosBoundReset() clears the start guard. */
        PlaybackStampNew(context);
        ret = context->container->selectedContainer->Command(context, containerCmd, pos);
        if (ret == 0)
        {
#ifdef HAVE_KEYFRAME_TRICK
            /* the position was the picture of the trick play until now */
            trickResumePts = INVALID_PTS_VALUE;
#endif
            ret = context->output->Command(context, OUTPUT_CLEAR, NULL);
            if (ret < 0)
                playback_err("failed to clear output for seek\n");
        }
        else
        {
            PlaybackStampSet(context, oldStamp);
            playback_err("failed to queue seek\n");
        }
        context->playback->isSeeking = wasSeeking;
    } 
    else
    {
        playback_err("not possible\n");
        ret = cERR_PLAYBACK_ERROR;
    }

    playback_printf(10, "exiting with value %d\n", ret);

    return ret;
}

static int32_t PlaybackSeek(Context_t  *context, int64_t *pos, uint8_t absolute)
{
    return PlaybackSeekCmd(context, pos, absolute ? CONTAINER_SEEK_ABS : CONTAINER_SEEK);
}

static int32_t PlaybackPts(Context_t  *context, int64_t *pts)
{
    int32_t ret = cERR_PLAYBACK_NO_ERROR;

    playback_printf(20, "\n");

    *pts = 0;

    if (context->playback->isPlaying)
    {
        ret = context->output->Command(context, OUTPUT_PTS, pts);
#ifdef HAVE_KEYFRAME_TRICK
        /* the position in the stream, not the scaled PTS of the trick play */
        if (ret == 0 && (context->playback->isForwarding || context->playback->BackWard))
        {
            context->container->selectedContainer->Command(context, CONTAINER_TRICK_PTS, pts);
        }
#endif
    } 
    else
    {
        playback_err("not possible\n");
        ret = cERR_PLAYBACK_ERROR;
    }

    playback_printf(20, "exiting with value %d\n", ret);

    return ret;
}

static int32_t PlaybackGetFrameCount(Context_t  *context, int64_t *frameCount) 
{
    int ret = cERR_PLAYBACK_NO_ERROR;

    playback_printf(20, "\n");

    *frameCount = 0;

    if (context->playback->isPlaying) 
    {
        ret = context->output->Command(context, OUTPUT_GET_FRAME_COUNT, frameCount);
    } else
    {
        playback_err("not possible\n");
        ret = cERR_PLAYBACK_ERROR;
    }

    playback_printf(20, "exiting with value %d\n", ret);

    return ret;
}

static int32_t PlaybackLength(Context_t  *context, int64_t *length) 
{
    int32_t ret = cERR_PLAYBACK_NO_ERROR;

    playback_printf(20, "\n");

    *length = -1;

    if (context->playback->isPlaying) 
    {
        if (context->container && context->container->selectedContainer)
        {
            context->container->selectedContainer->Command(context, CONTAINER_LENGTH, length);
        }
    } 
    else
    {
        playback_err("not possible\n");
        ret = cERR_PLAYBACK_ERROR;
    }

    playback_printf(20, "exiting with value %d\n", ret);
    return ret;
}

static int32_t PlaybackSwitchAudio(Context_t  *context, int32_t *track)
{
    int32_t ret = cERR_PLAYBACK_NO_ERROR;
    int32_t curtrackid = 0;
    int32_t nextrackid = 0;

    playback_printf(10, "\n");

    if (context && context->playback && context->playback->isPlaying)
    {
        if (context->manager && context->manager->audio)
        {
            context->manager->audio->Command(context, MANAGER_GET, &curtrackid);
            /* ServiceApp stellt gleich nach dem Start seine gecachte Tonspur
             * wieder her, meist die ohnehin schon aktive: dann nichts zu tun,
             * kein unnoetiger MANAGER_SET/CONTAINER_SWITCH_AUDIO-Umweg. */
            if (curtrackid == *track)
            {
                playback_printf(10, "track %d plays already\n", *track);
                return cERR_PLAYBACK_NO_ERROR;
            }
            context->manager->audio->Command(context, MANAGER_SET, track);
            context->manager->audio->Command(context, MANAGER_GET, &nextrackid);
        }
        else
        {
            playback_err("switch audio not possible\n");
            ret = cERR_PLAYBACK_ERROR;
        }

        if(nextrackid != curtrackid)
        {
            PlaybackStampNew(context);

            //PlaybackPause(context);
            if (context->output && context->output->audio)
            {
                context->output->audio->Command(context, OUTPUT_SWITCH, (void*)"audio");
            }

            if (context->container && context->container->selectedContainer)
            {
                context->container->selectedContainer->Command(context, CONTAINER_SWITCH_AUDIO, &nextrackid);
            }
            //PlaybackContinue(context);
        }
    } 
    else
    {
        playback_err("switch audio not possible\n");
        ret = cERR_PLAYBACK_ERROR;
    }

    playback_printf(10, "exiting with value %d\n", ret);
    return ret;
}

static int32_t PlaybackSwitchSubtitle(Context_t  *context, int32_t *track) 
{
    int32_t ret = cERR_PLAYBACK_NO_ERROR;
    int32_t curtrackid = -1;
    int32_t nextrackid = -1;

    playback_printf(10, "Track: %d\n", *track);

    if (context && context->playback && context->playback->isPlaying )
    {
        if (context->manager && context->manager->subtitle) 
        {
            context->manager->subtitle->Command(context, MANAGER_GET, &curtrackid);
            context->manager->subtitle->Command(context, MANAGER_SET, track);
            context->manager->subtitle->Command(context, MANAGER_GET, &nextrackid);

            /* Auch beim Abschalten (nextrackid == -1) den Container benachrichtigen:
             * sonst bleibt die zuletzt aktive Spur dauerhaft auf AVDISCARD_DEFAULT und
             * wird weiter gelesen/dekodiert, obwohl sie gar nicht mehr angezeigt wird. */
            if (curtrackid != nextrackid)
            {
                if (context->output && context->output->subtitle)
                {
                    context->output->subtitle->Command(context, OUTPUT_SWITCH, (void*)"subtitle");
                }

                if (context->container && context->container->selectedContainer)
                {
                    context->container->selectedContainer->Command(context, CONTAINER_SWITCH_SUBTITLE, &nextrackid);
                }
            }
        } 
        else
        {
            ret = cERR_PLAYBACK_ERROR;
            playback_err("no subtitle\n");
        }
    } 
    else
    {
        playback_err("not possible\n");
        ret = cERR_PLAYBACK_ERROR;
    }

    playback_printf(10, "exiting with value %d\n", ret);

    return ret;
}

static int32_t PlaybackInfo(Context_t  *context, char **infoString) 
{
    int32_t ret = cERR_PLAYBACK_NO_ERROR;

    playback_printf(10, "\n");

    /* konfetti comment: 
     * removed if clause here (playback running) because its 
     * not necessary for all container. e.g. in case of ffmpeg 
     * container playback must not play to get the info.
     */
    if (context->container && context->container->selectedContainer)
    {
        context->container->selectedContainer->Command(context, CONTAINER_INFO, infoString);
    }

    playback_printf(10, "exiting with value %d\n", ret);

    return ret;
}

static int32_t Command(void* _context, PlaybackCmd_t command, void *argument) 
{
    Context_t* context = (Context_t*) _context; /* to satisfy compiler */
    int32_t ret = cERR_PLAYBACK_NO_ERROR;

    playback_printf(20, "Command %d\n", command);


    switch(command) 
    {
        case PLAYBACK_OPEN: 
        {
            ret = PlaybackOpen(context, (PlayFiles_t*)argument);
            break;
        }
        case PLAYBACK_CLOSE: 
        {
            ret = PlaybackClose(context);
            break;
        }
        case PLAYBACK_PLAY: 
        {
            ret = PlaybackPlay(context);
            break;
        }
        case PLAYBACK_STOP: 
        {
            ret = PlaybackStop(context);
            break;
        }
        case PLAYBACK_PAUSE: 
        {
            ret = PlaybackPause(context);
            break;
        }
        case PLAYBACK_CONTINUE: 
        {
            ret = PlaybackContinue(context);
            break;
        }
        case PLAYBACK_TERM: 
        {
            ret = PlaybackTerminate(context);
            break;
        }
        case PLAYBACK_SEEK: 
        {
            ret = PlaybackSeek(context, (int64_t*)argument, 0);
            break;
        }
        case PLAYBACK_SEEK_ABS: 
        {
            ret = PlaybackSeek(context, (int64_t*)argument, -1);
            break;
        }
        case PLAYBACK_SEEK_ABS_MS:
        {
            ret = PlaybackSeekCmd(context, (int64_t*)argument, CONTAINER_SEEK_ABS_MS);
            break;
        }
        case PLAYBACK_SEEK_ABS_MS_AFTER:
        {
            ret = PlaybackSeekCmd(context, (int64_t*)argument, CONTAINER_SEEK_ABS_MS_AFTER);
            break;
        }
        case PLAYBACK_PTS: 
        {
            ret = PlaybackPts(context, (int64_t*)argument);
            break;
        }
        case PLAYBACK_LENGTH: 
        {
            ret = PlaybackLength(context, (int64_t*)argument);
            break;
        }
        case PLAYBACK_SWITCH_AUDIO: 
        {
            ret = PlaybackSwitchAudio(context, (int*)argument);
            break;
        }
        case PLAYBACK_SWITCH_SUBTITLE: 
        {
            ret = PlaybackSwitchSubtitle(context, (int*)argument);
            break;
        }
        case PLAYBACK_INFO: 
        {
            ret = PlaybackInfo(context, (char**)argument);
            break;
        }
#ifdef HAVE_KEYFRAME_TRICK
        case PLAYBACK_FASTFORWARD:
        {
            ret = PlaybackTrick(context, *(int32_t *)argument);
            break;
        }
        case PLAYBACK_FASTBACKWARD:
        {
            ret = PlaybackTrick(context, -*(int32_t *)argument);
            break;
        }
#endif
        case PLAYBACK_GET_FRAME_COUNT: 
        { 
            ret = PlaybackGetFrameCount(context, (uint64_t*)argument);
            break;
        }
        default:
            playback_err("PlaybackCmd %d not supported!\n", command);
            ret = cERR_PLAYBACK_ERROR;
            break;
    }

    playback_printf(20, "exiting with value %d\n", ret);

    return ret;
}

/*
 * This is very unreadable and must be changed
 */
PlaybackHandler_t PlaybackHandler = {
    "Playback", //name
    -1,         //fd
    0,          //isFile
    0,          //isHttp
    0,          //isPlaying
    0,          //isPaused
    0,          //isForwarding
    0,          //isSeeking
    0,          //isCreationPhase
    0,          //BackWard
    0,          //SlowMotion
    0,          //Speed
    0,          //AVSync
    0,          //isVideo
    0,          //isAudio
    0,          //isSubtitle
    0,          //abortRequested
    &Command,   //Command
    NULL,       //uri
    0,          //size
    0,          //noprobe
    0,          //isLoopMode
    0,          //isTSLiveMode
    0,          //isDash
	10000,      //httpTimeout
    NULL,       //stamp
};
