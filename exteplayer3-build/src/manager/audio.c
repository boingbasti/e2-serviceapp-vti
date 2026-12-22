#define _GNU_SOURCE /* fuer PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP */
/*
 * audio manager handling.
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

/* ***************************** */
/* Includes                      */
/* ***************************** */

#include <stdlib.h>
#include <string.h>
#include <pthread.h>

#include <libavformat/avformat.h>
#include "manager.h"
#include "common.h"
#include "debug.h"
#include "misc.h"

/* ***************************** */
/* Makros/Constants              */
/* ***************************** */
#define TRACKWRAP 20

/* Error Constants */
#define cERR_AUDIO_MGR_NO_ERROR        0
#define cERR_AUDIO_MGR_ERROR          -1

static const char FILENAME[] = __FILE__;

/* ***************************** */
/* Types                         */
/* ***************************** */

/* ***************************** */
/* Varaibles                     */
/* ***************************** */

static Track_t * Tracks = NULL;
static int TrackCount = 0;
static int CurrentTrack = 0; //TRACK[0] as default.

/* Statisch initialisiert (nicht per if(!initialized)-Lazy-Init) - sonst
 * koennten zwei Threads beim allerersten Aufruf gleichzeitig pthread_mutex_init()
 * auf demselben Mutex ausfuehren (undefiniertes Verhalten). */
static pthread_mutex_t track_mutex = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP;

/* ***************************** */
/* Prototypes                    */
/* ***************************** */

/* ***************************** */
/* Functions                     */
/* ***************************** */

/* Schuetzt Tracks[]/TrackCount/CurrentTrack vor gleichzeitigem Zugriff durch
 * den Play-Thread (ManagerAdd bei HLS-Kontextwechsel) und den stdin-Kommando-
 * Thread (TermThreadFun, z.B. Tracklisten-Abfrage/Tonspurwechsel). Rekursiv,
 * da MANAGER_LIST intern erneut in Command() (MANAGER_ADD) hineinruft.
 */
static void getTrackMutex(void)
{
    pthread_mutex_lock(&track_mutex);
}

static void releaseTrackMutex(void)
{
    pthread_mutex_unlock(&track_mutex);
}

static int ManagerAdd(Context_t  *context, Track_t track) {

    audio_mgr_printf(10, "%s::%s name=\"%s\" encoding=\"%s\" id=%d\n", FILENAME, __FUNCTION__, track.Name, track.Encoding, track.Id);

    if (Tracks == NULL) 
    {
        Tracks = malloc(sizeof(Track_t) * TRACKWRAP);
        int i;
        for (i = 0; i < TRACKWRAP; i++)
        {
            Tracks[i].Id = -1;
        }
    }

    if (Tracks == NULL)
    {
        audio_mgr_err("%s:%s malloc failed\n", FILENAME, __FUNCTION__);
        return cERR_AUDIO_MGR_ERROR;
    }

    int i = 0;
    for (i = 0; i < TRACKWRAP; i++) 
    {
        if (Tracks[i].Id == track.Id)
        {
            /* Siehe video.c: AVIdx muss bei Kontext-Wechsel aktualisiert
             * werden, sonst werden Pakete des neuen Kontexts stillschweigend
             * verworfen.
             */
            freeTrack(&Tracks[i]);
            copyTrack(&Tracks[i], &track);
            Tracks[i].pending = 0;
            return cERR_AUDIO_MGR_NO_ERROR;
        }
    }

    if (TrackCount < TRACKWRAP) 
    {
        copyTrack(&Tracks[TrackCount], &track);
        TrackCount++;
    } 
    else 
    {
        audio_mgr_err("%s:%s TrackCount out if range %d - %d\n", FILENAME, __FUNCTION__, TrackCount, TRACKWRAP);
        return cERR_AUDIO_MGR_ERROR;
    }

    if (TrackCount > 0)
    {
        context->playback->isAudio = 1;
    }

    audio_mgr_printf(10, "%s::%s\n", FILENAME, __FUNCTION__);
    return cERR_AUDIO_MGR_NO_ERROR;
}

static TrackDescription_t* ManagerList(Context_t  *context __attribute__((unused))) 
{
    int i = 0;
    TrackDescription_t *tracklist = NULL;

    audio_mgr_printf(10, "%s::%s\n", FILENAME, __FUNCTION__);
    if (Tracks != NULL) 
    {
        /* calloc statt malloc: TrackDescription_t hat Felder (z.B. channels),
         * die hier unten nicht fuer jeden Eintrag explizit gesetzt werden -
         * ohne Nullinitialisierung waere das Garbage statt 0/unbekannt. */
        tracklist = calloc((TrackCount) + 1, sizeof(TrackDescription_t));
        if (tracklist == NULL)
        {
            audio_mgr_err("%s:%s malloc failed\n", FILENAME, __FUNCTION__);
            return NULL;
        }

        int j = 0;
        for (i = 0; i < TrackCount; ++i)
        {
            if (Tracks[i].pending || Tracks[i].Id < 0)
            {
                continue;
            }

            tracklist[j].Id = Tracks[i].Id;
            tracklist[j].Name = strdup(Tracks[i].Name);
            tracklist[j].Encoding = strdup(Tracks[i].Encoding);
            {
                int live_ch = container_ffmpeg_audio_live_channels(Tracks[i].Id);
                tracklist[j].channels = live_ch > 0 ? live_ch : Tracks[i].channels;
            }
            tracklist[j].source_codec = Tracks[i].source_codec;
            ++j;
        }
        tracklist[j].Id = -1;
    }
    //audio_mgr_printf(10, "%s::%s return %p (%d - %d)\n", FILENAME, __FUNCTION__, tracklist, j, TrackCount);

    return tracklist;
}

static int ManagerDel(Context_t * context) {

    int i = 0;

    audio_mgr_printf(10, "%s::%s\n", FILENAME, __FUNCTION__);

    if(Tracks != NULL)
    {
        for (i = 0; i < TrackCount; i++)
        {
            freeTrack(&Tracks[i]);
        }
        free(Tracks);
        Tracks = NULL;
    } 
    else
    {
        audio_mgr_err("%s::%s nothing to delete!\n", FILENAME, __FUNCTION__);
        return cERR_AUDIO_MGR_ERROR;
    }

    TrackCount = 0;
    CurrentTrack = 0;
    context->playback->isAudio = 0;

    audio_mgr_printf(10, "%s::%s return no error\n", FILENAME, __FUNCTION__);

    return cERR_AUDIO_MGR_NO_ERROR;
}


static int Command(void  *_context, ManagerCmd_t command, void * argument)
{
    Context_t  *context = (Context_t*) _context;
    int ret = cERR_AUDIO_MGR_NO_ERROR;

    audio_mgr_printf(10, "%s::%s\n", FILENAME, __FUNCTION__);

    getTrackMutex();

    switch(command)
    {
    case MANAGER_ADD:
    {
        Track_t * track = argument;
        ret = ManagerAdd(context, *track);
        break;
    }
    case MANAGER_LIST:
    {
        /* container_ffmpeg_update_tracks() holt selbst den Container-rwlock
         * im Write-Modus (getMutex_wr) und ruft darin ManagerAdd() auf. Der
         * Play-Thread haelt beim Paket-Verarbeiten denselben rwlock im Read-
         * Modus und will dabei track_mutex (ueber diese Command()-Funktion).
         * track_mutex hier zu halten wuerde daher zu einer AB-BA-Verklemmung
         * mit dem rwlock fuehren - deshalb kurz freigeben, ManagerAdd() ist
         * durch den erneuten Command()-Einstieg trotzdem geschuetzt. */
        releaseTrackMutex();
        container_ffmpeg_update_tracks(context, context->playback->uri, 0);
        getTrackMutex();
        *((TrackDescription_t **)argument) = ManagerList(context);
        break;
    }
    case MANAGER_REF_LIST:
    {
        *((Track_t **)argument) = Tracks;
        break;
    }
    case MANAGER_REF_LIST_SIZE:
    {
        *((int*)argument) = TrackCount;
        break;
    }
    
    case MANAGER_GET: 
    {
        audio_mgr_printf(20, "%s::%s MANAGER_GET\n", FILENAME, __FUNCTION__);

        if ((TrackCount > 0) && (CurrentTrack >=0))
        {
            *((int*)argument) = (int)Tracks[CurrentTrack].Id;
        }
        else
        {
            *((int*)argument) = (int)-1;
        }
    break;
    }
    case MANAGER_GET_TRACK_DESC: 
    {
        if ((TrackCount > 0) && (CurrentTrack >=0))
        {
            TrackDescription_t *track =  malloc(sizeof(TrackDescription_t));
            *((TrackDescription_t**)argument) = track;
            if (track)
            {
                memset(track, 0, sizeof(TrackDescription_t));
                track->Id       = Tracks[CurrentTrack].Id;
                track->Name     = strdup(Tracks[CurrentTrack].Name);
                track->Encoding = strdup(Tracks[CurrentTrack].Encoding);
                {
                    int live_ch = container_ffmpeg_audio_live_channels(Tracks[CurrentTrack].Id);
                    track->channels = live_ch > 0 ? live_ch : Tracks[CurrentTrack].channels;
                }
                track->source_codec = Tracks[CurrentTrack].source_codec;
            }
        }
        else
        {
            *((TrackDescription_t**)argument) = NULL;
        }
    break;
    }
    case MANAGER_GET_TRACK: 
    {
        audio_mgr_printf(20, "%s::%s MANAGER_GET_TRACK\n", FILENAME, __FUNCTION__);

        if ((TrackCount > 0) && (CurrentTrack >=0))
        {
            *((Track_t**)argument) = (Track_t*) &Tracks[CurrentTrack];
        }
        else
        {
            *((Track_t**)argument) = NULL;
        }
        break;
    }
    case MANAGER_GETENCODING:
    {
        if ((TrackCount > 0) && (CurrentTrack >=0))
        {
            /* Transkodierte Spuren werden mit dem Zielcodec an den DVB-Writer gemeldet */
            *((char**)argument) = (char *)strdup(Tracks[CurrentTrack].transcode == 1 ? "A_AC3" :
                                                 Tracks[CurrentTrack].transcode == 2 ? "A_AAC" :
                                                 Tracks[CurrentTrack].transcode == 4 ? "A_EAC3" :
                                                 Tracks[CurrentTrack].Encoding);
        }
        else
        {
            *((char**)argument) = (char *)strdup("");
        }
        break;
    }
    case MANAGER_GETNAME:
    {
        if ((TrackCount > 0) && (CurrentTrack >=0))
        {
            *((char**)argument) = (char *)strdup(Tracks[CurrentTrack].Name);
        }
        else
        {
            *((char**)argument) = (char *)strdup("");
        }
        break;
    }
    case MANAGER_SET:
    {
        int i;
        audio_mgr_printf(20, "%s::%s MANAGER_SET id=%d\n", FILENAME, __FUNCTION__, *((int*)argument));

        for (i = 0; i < TrackCount; i++)
        {
            if (Tracks[i].Id == *((int*)argument)) 
            {
                CurrentTrack = i;
                break;
            }
        }

        if (i == TrackCount) 
        {
            audio_mgr_err("%s::%s track id %d unknown\n", FILENAME, __FUNCTION__, *((int*)argument));
            ret = cERR_AUDIO_MGR_ERROR;
        }
        break;
    }
    case MANAGER_DEL:
    {
        ret = ManagerDel(context);
        break;
    }
    case MANAGER_INIT_UPDATE:
    {
        int i;
        for (i = 0; i < TrackCount; i++)
        {
            Tracks[i].pending = 1;
        }
        break;
    }
    default:
        audio_mgr_err("%s::%s ContainerCmd %d not supported!\n", FILENAME, __FUNCTION__, command);
        ret = cERR_AUDIO_MGR_ERROR;
        break;
    }

    audio_mgr_printf(10, "%s:%s: returning %d\n", FILENAME, __FUNCTION__,ret);

    releaseTrackMutex();

    return ret;
}


struct Manager_s AudioManager = {
    "Audio",
    &Command,
	NULL,
    NULL
};
