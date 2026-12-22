/*
 * eplayer3: command line playback using libeplayer3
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
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include <fcntl.h>
#include <unistd.h>
#include <getopt.h>
#include <sched.h>
#include <signal.h>
#include <inttypes.h>
#include <stdarg.h>

#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/resource.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <errno.h>

#include <pthread.h>

#include "strbuffer.h"
#include "common.h"
#include "misc.h"

#include "debug.h"

#define DUMP_BOOL(x) 0 == x ? "false"  : "true"

extern int ffmpeg_av_dict_set(const char *key, const char *value, int flags);
extern int64_t av_gettime_relative(void);
extern int LinuxDvbEac3RestartState(void);
extern uint32_t PlaybackStampNew(Context_t *context);
extern void       aac_software_decoder_set(const int32_t val);
extern void  aac_latm_software_decoder_set(const int32_t val);
extern void        aac_pts_dejitter_set(const int32_t val);
extern void       dts_software_decoder_set(const int32_t val);
extern void       wma_software_decoder_set(const int32_t val);
extern void       ac3_software_decoder_set(const int32_t val);
extern void      eac3_software_decoder_set(const int32_t val);
extern void       mp3_software_decoder_set(const int32_t val);
extern void       amr_software_decoder_set(const int32_t val);
extern void    vorbis_software_decoder_set(const int32_t val);
extern void      opus_software_decoder_set(const int32_t val);

extern void            rtmp_proto_impl_set(const int32_t val);
extern void        flv2mpeg4_converter_set(const int32_t val);
extern void        sel_program_id_set(const int32_t val);
extern void      hls_quality_mode_set(const int32_t val);
extern void hls_audio_default_only_set(const int32_t val);
extern void        verbose_logging_set(const int32_t val);
extern void       pcm_audio_export_set(const int32_t val);
extern void        dts_ac3_transcoder_set(const int32_t val);
extern void     truehd_ac3_transcoder_set(const int32_t val);
extern void         aac_he_transcoder_set(const int32_t val);
extern int32_t       audio_transcode_caps(void);
extern int32_t       container_ffmpeg_chapters(void (*fn)(void *opaque, int32_t id, const ContainerChapter_t *chapter), void *opaque);
extern int           cover_path_set(const char *path);

extern void pcm_resampling_set(int32_t val);
extern void stereo_software_decoder_set(int32_t val);
extern void pcm_audio_channel_set(const int32_t val);
extern void insert_pcm_as_lpcm_set(int32_t val);
extern void progressive_playback_set(int32_t val);

extern OutputHandler_t         OutputHandler;
extern PlaybackHandler_t       PlaybackHandler;
extern ContainerHandler_t      ContainerHandler;
extern ManagerHandler_t        ManagerHandler;

static Context_t *g_player = NULL;

/* Dual mono channel (left 0, stereo 1, right 2), matching iAudioChannelSelection. */
static int g_audio_channel = OUTPUT_AUDIO_CHANNEL_STEREO;

static int ParseAudioChannel(const char *text)
{
    if (!strcmp(text, "0") || !strcmp(text, "left"))
        return OUTPUT_AUDIO_CHANNEL_LEFT;
    if (!strcmp(text, "1") || !strcmp(text, "stereo"))
        return OUTPUT_AUDIO_CHANNEL_STEREO;
    if (!strcmp(text, "2") || !strcmp(text, "right"))
        return OUTPUT_AUDIO_CHANNEL_RIGHT;
    return -1;
}

static int SelectAudioChannel(int channel)
{
    g_audio_channel = channel;
    pcm_audio_channel_set(channel);
    return g_player->output->Command(g_player, OUTPUT_AUDIO_CHANNEL, &channel);
}

static void TerminateAllSockets(void)
{
    int i;
    for(i=0; i<1024; ++i)
    {
        if( 0 == shutdown(i, SHUT_RDWR) )
        {
            /* yes, I know that this is not good practice and I know what this could cause 
             * but in this use case it can be accepted. 
             * We must close socket because without closing it recv will return 0 (after shutdown)
             * 0 is not correctly handled by external libraries
             */
            close(i);
        }
    }
}

static int g_pfd[2] = {-1, -1}; /* Used to wake terminate thread and kbhit */
static int isPlaybackStarted = 0;
static pthread_mutex_t playbackStartMtx;

static int32_t g_windows_width = 1280;
static int32_t g_windows_height = 720;
static char *g_graphic_sub_path;
static int tracks_cache_disabled = 0;

const char* GetGraphicSubPath()
{
    return g_graphic_sub_path;
}

int32_t GetGraphicWindowWidth()
{
    return g_windows_width;
}

int32_t GetGraphicWindowHeight()
{
    return g_windows_height;
}

void E2iSendMsg(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vfprintf(stderr, format, args);
    va_end(args);
}

/* Laenge einer gueltigen UTF-8-Sequenz (2..4 Bytes, kein Overlong, kein
 * Surrogate, <= U+10FFFF), 0 sonst (skyjet18 fd0635a). */
static size_t Utf8SequenceLength(const unsigned char *p)
{
    unsigned char lo = 0x80;
    unsigned char hi = 0xBF;
    size_t len;
    size_t i;

    if (p[0] >= 0xC2 && p[0] <= 0xDF)
    {
        len = 2;
    }
    else if (p[0] >= 0xE0 && p[0] <= 0xEF)
    {
        len = 3;
        if (p[0] == 0xE0)
            lo = 0xA0;
        else if (p[0] == 0xED)
            hi = 0x9F;
    }
    else if (p[0] >= 0xF0 && p[0] <= 0xF4)
    {
        len = 4;
        if (p[0] == 0xF0)
            lo = 0x90;
        else if (p[0] == 0xF4)
            hi = 0x8F;
    }
    else
    {
        return 0;
    }

    if (p[1] < lo || p[1] > hi)
    {
        return 0;
    }
    for (i = 2; i < len; ++i)
    {
        if ((p[i] & 0xC0) != 0x80)
        {
            return 0;
        }
    }
    return len;
}

/* Escapet '"', '\\', Steuerzeichen und ungueltige UTF-8-Bytes (\u00xx) fuer
 * JSON-Strings, schneidet bei knapper Puffergroesse nie mitten in einer
 * Escape- oder UTF-8-Sequenz ab (skyjet18 fd0635a). */
static const char *JsonEscape(char *dst, size_t size, const char *src)
{
    const unsigned char *p = (const unsigned char *)(src ? src : "");
    size_t pos = 0;

    if (size == 0)
        return "";

    while (*p)
    {
        size_t in = 1;
        size_t out = 1;

        if (*p == '"' || *p == '\\' || *p == '\b' || *p == '\f' ||
            *p == '\n' || *p == '\r' || *p == '\t')
        {
            out = 2;
        }
        else if (*p < 0x20)
        {
            out = 6;
        }
        else if (*p >= 0x80)
        {
            in = Utf8SequenceLength(p);
            if (in)
            {
                out = in;
            }
            else
            {
                in = 1;
                out = 6;
            }
        }

        if (pos + out >= size)
            break;

        if (out == 1)
        {
            dst[pos++] = (char)*p;
        }
        else if (out == 2 && in == 1)
        {
            dst[pos++] = '\\';
            switch (*p)
            {
                case '\b': dst[pos++] = 'b'; break;
                case '\f': dst[pos++] = 'f'; break;
                case '\n': dst[pos++] = 'n'; break;
                case '\r': dst[pos++] = 'r'; break;
                case '\t': dst[pos++] = 't'; break;
                default:   dst[pos++] = (char)*p; break;
            }
        }
        else if (out == 6 && in == 1)
        {
            pos += (size_t)snprintf(dst + pos, size - pos, "\\u%04x", (unsigned int)*p);
        }
        else
        {
            memcpy(dst + pos, p, in);
            pos += in;
        }
        p += in;
    }
    dst[pos] = '\0';
    return dst;
}

static int ParseSeekMs(const char *text, int64_t *ms)
{
    const char *p = text;
    int64_t seconds = 0;
    int64_t fraction = 0;
    int negative = 0;
    int digits = 0;
    int fractional = 0;
    int scale = 100;

    *ms = 0;
    while (' ' == *p || '\t' == *p)
    {
        ++p;
    }
    if ('-' == *p || '+' == *p)
    {
        negative = '-' == *p;
        ++p;
    }
    for (; *p >= '0' && *p <= '9'; ++p, ++digits)
    {
        if (seconds < 1000000000000LL)
        {
            seconds = seconds * 10 + (*p - '0');
        }
    }
    if ('.' == *p)
    {
        fractional = 1;
        for (++p; *p >= '0' && *p <= '9'; ++p, ++digits)
        {
            fraction += (*p - '0') * scale;
            scale /= 10;
        }
    }
    if (!digits)
    {
        return -1;
    }
    *ms = seconds * 1000 + fraction;
    if (negative)
    {
        *ms = -*ms;
    }
    return fractional;
}

void E2iStartMsg(void)
{
    flockfile(stderr);
}

void E2iEndMsg(void)
{
    funlockfile(stderr);
}


static void TerminateWakeUp()
{
    int ret = write(g_pfd[1], "x", 1);
    if (ret != 1) {
        printf("TerminateWakeUp write return %d\n", ret);
    }
}

static void *TermThreadFun(void *arg)
{
    const char *socket_path = "/tmp/.exteplayerterm.socket";
    struct sockaddr_un addr;
    int fd = -1;
    int cl = -1;
    int nfds = 1;
    fd_set readfds;
    
    unlink(socket_path);
    if ( (fd = socket(AF_UNIX, SOCK_STREAM, 0)) == -1) 
    {
        perror("TermThreadFun socket error");
        goto finish;
    }

    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, socket_path, sizeof(addr.sun_path)-1);

    if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) == -1) 
    {
        perror("TermThreadFun bind error");
        goto finish;
    }

    if (listen(fd, 1) == -1) 
    {
        perror("TermThreadFun listen error");
        goto finish;
    }

    FD_ZERO(&readfds);
    FD_SET(g_pfd[0], &readfds);
    FD_SET(fd, &readfds);
    
    nfds = fd > g_pfd[0] ? fd + 1 : g_pfd[0] + 1;
    
    while (select(nfds, &readfds, NULL, NULL, NULL) == -1 
           && errno == EINTR)
    {
        /* Restart if interrupted by signal */
        continue;
    }
    
    if (FD_ISSET(fd, &readfds))
    {
        pthread_mutex_lock(&playbackStartMtx);
        PlaybackDieNow(1);
        if (isPlaybackStarted)
            TerminateAllSockets();
        else
            kill(getpid(), SIGINT);
        pthread_mutex_unlock(&playbackStartMtx);
    }

finish:
    close(cl);
    close(fd);
    pthread_exit(NULL);
    
}

static char *map_inter_file_path(const char *filename)
{
    char *filename2 = NULL;

    if( strncmp(filename, "iptv://", 7) == 0 )
    {
        FILE *f = fopen(filename + 7, "r");
        if( f != NULL )
        {
            fseek(f, 0L, SEEK_END);
            size_t file_size = ftell(f);
            rewind(f);

            filename2 = malloc(file_size+2);
            size_t num = fread(filename2, 1, file_size, f);
            fclose(f);

            if (num > 0 && filename2[num-1] == '\n')
            {
                filename2[num-1] = '\0';
            }
            else
            {
                filename2[num] = '\0';
            }
            filename = filename2;
        }
        else
        {
            return NULL;
        }
    }

    size_t filename_len = strlen(filename);
    const char *filname_prefix = "";

    if( strstr(filename, "://") == NULL )
    {
        filname_prefix = "file://";
        filename_len += strlen(filname_prefix);
    }

    char *ret = malloc(filename_len+2);
    strcpy(ret, filname_prefix);
    strcat(ret, filename);

    if( filename2 )
    {
        free(filename2);
    }

    return ret;
}

/**
 * This is workaround for images where ServiceApp doesn't support suburi parameter used to pass second (audio) file for playback.
 * We will handle suburi parameter here, so this will work with any ServiceApp version.
 */
static void process_suburi(PlayFiles_t *play_files)
{
    if(play_files->szSecondFile)
    {
        return;
    }

    char *orig_file = play_files->szFirstFile;

    if( strncmp(orig_file, "http://", 7) != 0 && strncmp(orig_file, "https://", 8) != 0 )
    {
        return;
    }

    const char *p = strstr(orig_file, "&suburi=");

    if( p )
    {
        size_t part_len = (size_t) (p - orig_file);

        play_files->szFirstFile = malloc(part_len + 1);
        memcpy(play_files->szFirstFile, orig_file, part_len);
        play_files->szFirstFile[part_len] = '\0';

        part_len = strlen(p + 8);
        play_files->szSecondFile = malloc(part_len + 1);
        memcpy(play_files->szSecondFile, p+8, part_len);
        play_files->szSecondFile[part_len] = '\0';

        free(orig_file);
    }
}

static int kbhit(int waitMs)
{
    struct timeval tv;
    fd_set readfds;

    if (waitMs < 1)
        waitMs = 1;
    tv.tv_sec = waitMs / 1000;
    tv.tv_usec = (waitMs % 1000) * 1000;

    FD_ZERO(&readfds);
    FD_SET(0,&readfds);
    FD_SET(g_pfd[0], &readfds);

    if(-1 == select(g_pfd[0] + 1, &readfds, NULL, NULL, &tv))
    {
        return 0;
    }

    if(FD_ISSET(0, &readfds))
    {
        return 1;
    }

    return 0;
}

/* Einmaliger Audio-Decoder-Neustart plus 0s-Seek fuer DD+ Passthrough auf
 * VU+ Ultimo 4K / Duo 4K SE (skyjet18 v189 / OpenBH). */
static void Eac3PassthroughRestart(void)
{
    int64_t sec = 0;

    if (!g_player || !g_player->playback || !g_player->playback->isPlaying ||
        g_player->playback->isPaused)
        return;
    PlaybackStampNew(g_player);
    if (g_player->output && g_player->output->audio)
        g_player->output->audio->Command(g_player, OUTPUT_SWITCH, (void*)"audio");
    g_player->playback->Command(g_player, PLAYBACK_SEEK, (void*)&sec);
}

/* Nativer DD+-Stream auf VU+ Ultimo 4K / Duo 4K SE: zweiter 0s-Seek nach
 * EAC3_RESEEK_DEFAULT_MS (EP3_EAC3_RESEEK_MS=0 schaltet ihn ab). */
#define EAC3_RESEEK_DEFAULT_MS 2000

static int64_t eac3ReseekAt = 0;

static void Eac3ReseekSchedule(void)
{
    const char *env = getenv("EP3_EAC3_RESEEK_MS");
    int ms = env ? atoi(env) : EAC3_RESEEK_DEFAULT_MS;
    Track_t *track = NULL;
    int64_t length = 0;

    eac3ReseekAt = 0;
    if (ms <= 0 || !g_player || !g_player->playback ||
        g_player->playback->isTSLiveMode || g_player->playback->isDash)
        return;
    if (g_player->playback->Command(g_player, PLAYBACK_LENGTH, &length) < 0 || length <= 0)
        return;
    if (!g_player->manager || !g_player->manager->audio ||
        g_player->manager->audio->Command(g_player, MANAGER_GET_TRACK, &track) < 0 ||
        !track || track->transcode || track->inject_as_pcm)
        return;
    eac3ReseekAt = av_gettime_relative() / 1000 + ms;
}

static int Eac3ReseekCancelledBy(const char *cmd)
{
    if ('k' == cmd[0] || 'g' == cmd[0] || 'p' == cmd[0] || 'f' == cmd[0] || 'b' == cmd[0])
        return 1;
    if ('a' == cmd[0] && 'i' == cmd[1])
        return 1;
    if ('a' == cmd[0] && (isdigit((unsigned char)cmd[1]) || '-' == cmd[1]))
    {
        int32_t current = -1;

        if (g_player->manager && g_player->manager->audio &&
            g_player->manager->audio->Command(g_player, MANAGER_GET, &current) == 0 &&
            current == atoi(cmd + 1))
            return 0;
        return 1;
    }
    return 0;
}

static int Eac3ReseekCheck(int *waitMs)
{
    int64_t left;
    int64_t sec = 0;

    if (!eac3ReseekAt)
        return 0;
    left = eac3ReseekAt - av_gettime_relative() / 1000;
    if (left > 0)
    {
        if (left < *waitMs)
            *waitMs = (int)left;
        return 0;
    }
    eac3ReseekAt = 0;
    if (g_player->playback && g_player->playback->isPlaying && !g_player->playback->isPaused &&
        !g_player->playback->isForwarding && !g_player->playback->BackWard)
        g_player->playback->Command(g_player, PLAYBACK_SEEK, (void*)&sec);
    return 1;
}

/* Nicht blockierendes Lesen eines Kommandos. Das Ende einer Steuer-Pipe
 * (oder eines Sockets) bedeutet, dass die schreibende Gegenseite weg ist:
 * wird als Stopp-Kommando gewertet. Ein Terminal, /dev/null oder eine
 * normale Datei auf stdin verhalten sich wie bisher, ein Player ohne
 * Steuer-Pipe spielt also weiterhin bis zum Ende durch. */
static char *ReadCommand(char *buff, int size)
{
    struct stat st;

    if (fgets(buff, size, stdin))
    {
        return buff;
    }
    if (feof(stdin) && 0 == fstat(fileno(stdin), &st) &&
        (S_ISFIFO(st.st_mode) || S_ISSOCK(st.st_mode)))
    {
        strcpy(buff, "q\n");
        return buff;
    }
    return NULL;
}

static void SetBuffering()
{
    static char buff[2048];
    memset( buff, '\0', sizeof(buff));
    if( setvbuf(stderr, buff, _IOLBF, sizeof(buff)) )
    {
        printf("SetBuffering: failed to change the buffer of stderr\n");
    }
    
    // make fgets not blocking 
    int flags = fcntl(stdin->_fileno, F_GETFL, 0); 
    fcntl(stdin->_fileno, F_SETFL, flags | O_NONBLOCK); 
}

static void SetNice(int prio)
{
#if 0
    setpriority(PRIO_PROCESS, 0, -8);
    
    int prio = sched_get_priority_max(SCHED_RR) / 2;
    struct sched_param param = {
        .sched_priority = prio
    };
    sched_setscheduler(0, SCHED_RR, &param);
#else
    int prevPrio = getpriority(PRIO_PROCESS, 0);
    if (-1 == setpriority(PRIO_PROCESS, 0, prio))
    {
        printf("setpriority - failed\n");
    }
#endif
}

static void FormatChapter(void *opaque, int32_t id, const ContainerChapter_t *chapter)
{
    strbuffer_t *line = opaque;
    size_t titleSize = strlen(chapter->title) * 6 + 1;
    char *title = malloc(titleSize);
    char head[96];

    snprintf(head, sizeof(head), "%s{\"id\":%d,\"s\":%"PRId64",\"e\":%"PRId64",\"t\":\"",
             id ? "," : "", id, chapter->start_ms, chapter->end_ms);
    strbuffer_add(line, head);
    strbuffer_add(line, title ? JsonEscape(title, titleSize, chapter->title) : "");
    strbuffer_add(line, "\"}");
    free(title);
}

static void SendChapters(void)
{
    strbuffer_t *line = strbuffer_init(256);

    if (NULL == line)
    {
        return;
    }
    strbuffer_add(line, "{\"c_l\":[");
    container_ffmpeg_chapters(FormatChapter, line);
    strbuffer_add(line, "]}\n");
    E2iSendMsg("%s", line->buffer ? line->buffer : "{\"c_l\":[]}\n");
    strbuffer_free(line);
}

static int HandleTracks(Manager_t *ptrManager, const PlaybackCmd_t playbackSwitchCmd, const char *argvBuff)
{
    int commandRetVal = 0;
    
    if (NULL == ptrManager || NULL == argvBuff || 2 != strnlen(argvBuff, 2))
    {
        return -1;
    }
    
    switch (argvBuff[1]) 
    {
        case 'l': 
        {
        	static int audioTracksCacheGen = 0;
        	int keep_cache = 1;
        	if ('a' == argvBuff[0] && ptrManager->tracks_cache != NULL)
        	{
        		int gen = container_ffmpeg_audio_info_gen();
        		if (gen != audioTracksCacheGen)
        		{
        			strbuffer_free( ptrManager->tracks_cache );
        			ptrManager->tracks_cache = NULL;
        		}
        	}
        	if( ptrManager->tracks_cache == NULL )
        	{
        		if ('a' == argvBuff[0])
        		{
        			audioTracksCacheGen = container_ffmpeg_audio_info_gen();
        		}
        		/* read tracks info into cache */
        		ptrManager->tracks_cache = strbuffer_init( 1024 );
        		char tmp_str[1024];

				TrackDescription_t *TrackList = NULL;
				ptrManager->Command(g_player, MANAGER_LIST, &TrackList);
				if( NULL != TrackList)
				{
					int i = 0;

					snprintf( tmp_str, sizeof(tmp_str), "{\"%c_%c\": [", argvBuff[0], argvBuff[1]);
					strbuffer_add( ptrManager->tracks_cache, tmp_str );

					for (i = 0; TrackList[i].Id >= 0; ++i)
					{
						if(0 < i)
						{
							strbuffer_add( ptrManager->tracks_cache, ", " );
						}

						/* "f" (is_forced) nur fuer Untertitel sinnvoll befuellt (siehe
						 * subtitle.c ManagerList) - bei Audio/Video bleibt das Feld in
						 * TrackDescription_t unbenutzt/uninitialisiert, deshalb hier nicht
						 * mit ausgeben, um keinen Garbage-Wert ins JSON zu schreiben. */
						char esc_name[512];
						const char *safe_name = JsonEscape(esc_name, sizeof(esc_name), TrackList[i].Name);
						if ('s' == argvBuff[0])
						{
							snprintf( tmp_str, sizeof(tmp_str), "{\"id\":%d,\"e\":\"%s\",\"n\":\"%s\",\"f\":%d}", TrackList[i].Id , TrackList[i].Encoding, safe_name, TrackList[i].is_forced);
						}
						else if ('a' == argvBuff[0])
						{
							/* "c" (channels) nur fuer Audio-Tracks sinnvoll befuellt (siehe
							 * audio.c ManagerList), fuer serviceapps iAudioTrackInfo/
							 * iServiceInformation-Erweiterung (sTagChannelMode/sUser+14).
							 * "o" (source_codec) ist der echte Quell-Codec vor einer evtl.
							 * Software-Decode-Entscheidung (siehe Track_t in manager.h),
							 * fuer sTagAudioCodec bei "A_IPCM"/"A_LPCM". */
							snprintf( tmp_str, sizeof(tmp_str), "{\"id\":%d,\"e\":\"%s\",\"n\":\"%s\",\"c\":%d,\"o\":\"%s\"}", TrackList[i].Id , TrackList[i].Encoding, safe_name, TrackList[i].channels, TrackList[i].source_codec ? TrackList[i].source_codec : "");
						}
						else
						{
							snprintf( tmp_str, sizeof(tmp_str), "{\"id\":%d,\"e\":\"%s\",\"n\":\"%s\"}", TrackList[i].Id , TrackList[i].Encoding, safe_name);
						}
						strbuffer_add( ptrManager->tracks_cache, tmp_str );

						free(TrackList[i].Encoding);
						free(TrackList[i].Name);
					}
					if (i == 0)
					{
						keep_cache = 0;
					}
					strbuffer_add( ptrManager->tracks_cache, "]}\n");
					free(TrackList);
				}
				else
				{
					// not tracks
					keep_cache = 0;
					snprintf( tmp_str, sizeof(tmp_str), "{\"%c_%c\": []}\n", argvBuff[0], argvBuff[1]);
					strbuffer_add( ptrManager->tracks_cache, tmp_str );
				}
        	}
        	E2iSendMsg("%s", ptrManager->tracks_cache->buffer );

        	if( tracks_cache_disabled || !keep_cache )
        	{
        		/* Leere Listen nicht dauerhaft cachen (z.B. spaet einsetzender
        		 * HLS-Ton, skyjet18 2736be2), sonst liefert der naechste Abruf
        		 * trotz neuer Spuren weiter []. */
				strbuffer_free( ptrManager->tracks_cache );
				ptrManager->tracks_cache = NULL;
        	}

            break;
        }
        case 'c': 
        {
            
            TrackDescription_t *track = NULL;
            ptrManager->Command(g_player, MANAGER_GET_TRACK_DESC, &track);
            if (NULL != track)
            {
                char esc_name[512];
                const char *safe_name = JsonEscape(esc_name, sizeof(esc_name), track->Name);
                if ('a' == argvBuff[0])
                {
                    E2iSendMsg("{\"%c_%c\":{\"id\":%d,\"e\":\"%s\",\"n\":\"%s\",\"c\":%d,\"o\":\"%s\"}}\n", argvBuff[0], argvBuff[1], track->Id , track->Encoding, safe_name, track->channels, track->source_codec ? track->source_codec : "");
                }
                else if ('s' == argvBuff[0])
                {
                    E2iSendMsg("{\"%c_%c\":{\"id\":%d,\"e\":\"%s\",\"n\":\"%s\"}}\n", argvBuff[0], argvBuff[1], track->Id , track->Encoding, safe_name);
                }
                else // video
                {
                    E2iSendMsg("{\"%c_%c\":{\"id\":%d,\"e\":\"%s\",\"n\":\"%s\",\"w\":%d,\"h\":%d,\"f\":%u,\"p\":%d,\"an\":%d,\"ad\":%d}}\n", \
                    argvBuff[0], argvBuff[1], track->Id , track->Encoding, safe_name, track->width, track->height, track->frame_rate, track->progressive, track->aspect_ratio_num, track->aspect_ratio_den);
                }
                free(track->Encoding);
                free(track->Name);
                free(track);
            }
            else
            {
                // no tracks
                if ('a' == argvBuff[0])
                {
                    E2iSendMsg("{\"%c_%c\":{\"id\":%d,\"e\":\"%s\",\"n\":\"%s\",\"c\":%d,\"o\":\"%s\"}}\n", argvBuff[0], argvBuff[1], -1, "", "", 0, "");
                }
                else if ('s' == argvBuff[0])
                {
                    E2iSendMsg("{\"%c_%c\":{\"id\":%d,\"e\":\"%s\",\"n\":\"%s\"}}\n", argvBuff[0], argvBuff[1], -1, "", "");
                }
                else // video
                {
                    E2iSendMsg("{\"%c_%c\":{\"id\":%d,\"e\":\"%s\",\"n\":\"%s\",\"w\":%d,\"h\":%d,\"f\":%u,\"p\":%d}}\n", argvBuff[0], argvBuff[1], -1, "", "", -1, -1, 0, -1);
                }
            }
            break;
        }
        default: 
        {
            /* switch command available only for audio and subtitle tracks */
            if ('a' == argvBuff[0] || 's' == argvBuff[0])
            {
                int ok = 0;
                int id = -1;
                if ('i' == argvBuff[1])
                {
                    int idx = -1;
                    ok = sscanf(argvBuff+2, "%d", &idx);
                    if (idx >= 0)
                    {
                        TrackDescription_t *TrackList = NULL;
                        ptrManager->Command(g_player, MANAGER_LIST, &TrackList);
                        if( NULL != TrackList) 
                        {
                            int i = 0;
                            for (i = 0; TrackList[i].Id >= 0; ++i) 
                            {
                                if (idx == i)
                                {
                                    id = TrackList[i].Id;
                                }
                                free(TrackList[i].Encoding);
                                free(TrackList[i].Name);
                            }
                            free(TrackList);
                        }
                    }
                    else
                    {
                        id = idx;
                    }
                }
                else
                {
                    ok = sscanf(argvBuff+1, "%d", &id);
                }
                
                if(id >= 0 || (1 == ok && id == -1))
                {
                    commandRetVal = g_player->playback->Command(g_player, playbackSwitchCmd, (void*)&id);
                    E2iSendMsg("{\"%c_%c\":{\"id\":%d,\"sts\":%d}}\n", argvBuff[0], 's', id, commandRetVal);
                }
            }
            break;
        }
    }
    
    return commandRetVal;
}

static void UpdateVideoTrack()
{
    HandleTracks(g_player->manager->video, (PlaybackCmd_t)-1, "vc");
}

static int ParseParams(int argc,char* argv[], PlayFiles_t *playbackFiles, int *pAudioTrackIdx, int *subtitleTrackIdx, uint32_t *linuxDvbBufferSizeMB)
{   
    int ret = 0;
    int c;
    int32_t pcmAudioExportRequested = 0;
    int xcode = 0; /* 1: -Z, 2: -X, 4: -Y, 8: --dts-eac3, 16: --truehd-eac3 */
    int xcode_eac3 = 0; /* -E */
    enum
    {
        OPT_DTS_AC3 = 0x100,
        OPT_TRUEHD_AC3,
        OPT_DTS_EAC3,
        OPT_TRUEHD_EAC3,
        OPT_HEAAC_AACLC,
        OPT_AUDIO_CHANNEL,
        OPT_COVER
    };
    static const struct option long_options[] =
    {
        {"dts-ac3",     no_argument, NULL, OPT_DTS_AC3},
        {"truehd-ac3",  no_argument, NULL, OPT_TRUEHD_AC3},
        {"dts-eac3",    no_argument, NULL, OPT_DTS_EAC3},
        {"truehd-eac3", no_argument, NULL, OPT_TRUEHD_EAC3},
        {"heaac-aaclc", no_argument, NULL, OPT_HEAAC_AACLC},
        {"audio-channel", required_argument, NULL, OPT_AUDIO_CHANNEL},
        {"cover",       required_argument, NULL, OPT_COVER},
        {NULL, 0, NULL, 0}
    };
    int digit_optind = 0;
    int aopt = 0, bopt = 0;
    char *copt = 0, *dopt = 0;
    while ( (c = getopt_long(argc, argv, "EZXYG:W:H:A:V:U:we3dlsrimvCa:j:n:x:u:c:h:o:p:P:t:9:0:1:4:5:6:7:f:b:F:S:O:T:L:Q:D:g:Ky", long_options, NULL)) != -1)
    {
        switch (c) 
        {
        case 'Z':
        case OPT_DTS_AC3:
            xcode |= 1;
            break;
        case 'X':
        case OPT_TRUEHD_AC3:
            xcode |= 2;
            break;
        case 'Y':
        case OPT_HEAAC_AACLC:
            xcode |= 4;
            break;
        case 'E':
            xcode_eac3 = 1;
            break;
        case OPT_DTS_EAC3:
            xcode |= 8;
            break;
        case OPT_TRUEHD_EAC3:
            xcode |= 16;
            break;
        case OPT_AUDIO_CHANNEL:
            g_audio_channel = ParseAudioChannel(optarg);
            if (g_audio_channel < 0)
            {
                printf("--audio-channel: left, stereo or right (0, 1, 2), not \"%s\"\n", optarg);
                g_audio_channel = OUTPUT_AUDIO_CHANNEL_STEREO;
                ret = -1;
            }
            break;
        case OPT_COVER:
            if (cover_path_set(optarg) < 0)
            {
                printf("Invalid --cover path (must be inside /tmp): \"%s\"\n", optarg ? optarg : "");
                ret = -1;
            }
            break;
        case 'G':
            g_graphic_sub_path = optarg;
            break;
        case 'W':
        {
            int val = atoi(optarg);
            if (val) g_windows_width = val;
            break;
        }
        case 'H':
        {
            int val = atoi(optarg);
            if (val) g_windows_height = val;
            break;
        }
        case 'a':
        {
            int flag = atoi(optarg);
            printf("AAC: %s decoder, AAC LATM: %s decoder\n",
                   flag & 0x01 ? "software" : "receiver", flag & 0x02 ? "software" : "receiver");
            aac_software_decoder_set(flag & 0x01);
            aac_latm_software_decoder_set(flag & 0x02);
            break;
        }
        case 'j':
            printf("AAC PTS dejitter threshold set to %d ms\n", atoi(optarg));
            aac_pts_dejitter_set(atoi(optarg));
            break;
        case 'e':
            printf("Software decoder will be used for EAC3 codec\n");
            eac3_software_decoder_set(1);
            break;
        case 'A':
            printf("Software decoder for AMR: %s\n", atoi(optarg) ? "on" : "off");
            amr_software_decoder_set(atoi(optarg));
            break;
        case 'V':
            printf("Software decoder for VORBIS: %s\n", atoi(optarg) ? "on" : "off");
            vorbis_software_decoder_set(atoi(optarg));
            break;
        case 'U':
            printf("Software decoder for OPUS: %s\n", atoi(optarg) ? "on" : "off");
            opus_software_decoder_set(atoi(optarg));
            break;
        case '3':
            printf("Software decoder will be used for AC3 codec\n");
            ac3_software_decoder_set(1);
            break;
        case 'd':
            printf("Software decoder will be used for DTS codec\n");
            dts_software_decoder_set(1);
            break;
        case 'm':
            printf("Software decoder will be used for MP3 codec\n");
            mp3_software_decoder_set(1);
            break;
        case 'w':
            printf("Software decoder will be used for WMA codec\n");
            wma_software_decoder_set(1);
            break;
        case 'l':
            printf("Audio software decoding as LPCM\n");
            insert_pcm_as_lpcm_set(1);
            break;
        case 's':
            printf("Software decoder will decode to stereo\n");
            stereo_software_decoder_set(1);
            break;
        case 'r':
            printf("Software decoder do not use PCM resampling\n");
            pcm_resampling_set(0);
            break;
        case 'o':
            printf("Set progressive download to %d\n", atoi(optarg));
            progressive_playback_set(atoi(optarg));
            break;
        case 'p':
            SetNice(atoi(optarg));
            break;
        case 'P':
            sel_program_id_set(atoi(optarg));
            break;
        case 'Q':
            printf("HLS start quality mode: %d (0=auto,1=lowest,2=highest)\n", atoi(optarg));
            hls_quality_mode_set(atoi(optarg));
            break;
        case 'D':
            printf("HLS audio default-only filter: %d\n", atoi(optarg));
            hls_audio_default_only_set(atoi(optarg));
            break;
        case 'g':
            printf("Verbose diagnostic logging: %d\n", atoi(optarg));
            verbose_logging_set(atoi(optarg));
            break;
        case 'K':
            printf("PCM audio export via FIFO enabled\n");
            pcm_audio_export_set(1);
            pcmAudioExportRequested = 1;
            break;
        case 'y':
            printf("Live-Sync start buffering enabled\n");
            setenv("EP3_LIVE_SYNC", "1", 1);
            break;
        case 't':
            *pAudioTrackIdx = atoi(optarg);
            break;
        case '9':
            *subtitleTrackIdx = atoi(optarg);
            break;
        case 'x':
            if (optarg[0] != '\0')
            {
                playbackFiles->szSecondFile = map_inter_file_path(optarg);
            }
            break;
        case 'h':
            ffmpeg_av_dict_set("headers", optarg, 0);
            break;
        case 'u':
            ffmpeg_av_dict_set("user_agent", optarg, 0);
            break;

        case 'c':
            printf("For now cookies should be set via headers option!\n");
            ffmpeg_av_dict_set("cookies", optarg, 0);
            break;
        case 'i':
            printf("Play in (infinity) loop.\n");
            PlaybackHandler.isLoopMode = 1;
            break;
        case 'v':
            printf("Use live TS stream mode.\n");
            PlaybackHandler.isTSLiveMode = 1;
            break;
        case 'n':
            printf("Force rtmp protocol implementation\n");
            rtmp_proto_impl_set(atoi(optarg));
            break;
        case 'C':
            printf("Disabling tracks cache\n");
            tracks_cache_disabled = 1;
            break;
        case '0':
            ffmpeg_av_dict_set("video_rep_index", optarg, 0);
            break;
        case '1':
            ffmpeg_av_dict_set("audio_rep_index", optarg, 0);
            break;
        case '4':
#ifdef HAVE_FLV2MPEG4_CONVERTER
            flv2mpeg4_converter_set(atoi(optarg));
#endif
            break;

        case '5':
            ffmpeg_av_dict_set("cenc_decryption_key", optarg, 0);
            break;

        case '6':
            ffmpeg_av_dict_set("cenc_decryption_video_key", optarg, 0);
            break;

        case '7':
            ffmpeg_av_dict_set("cenc_decryption_audio_key", optarg, 0);
            break;

        case 'f':
        {
            char *ffopt = strdup(optarg);
            char *ffval = strchr(ffopt, '=');
            if (ffval)
            {
                *ffval = '\0';
                ffval += 1;
                ffmpeg_av_dict_set(ffopt, ffval, 0);
            }
            free(ffopt);
            break;
        }
        case 'b':
            *linuxDvbBufferSizeMB = 1024 * 1024 * atoi(optarg);
            break;
        case 'S':
            playbackFiles->iFirstFileSize = (uint64_t) strtoull(optarg, (char **)NULL, 10);
            break;
        case 'O':
            playbackFiles->iFirstMoovAtomOffset = (uint64_t) strtoull(optarg, (char **)NULL, 10);
            break;
        case 'F':
            if (optarg[0] != '\0')
            {
                playbackFiles->szFirstMoovAtomFile = map_inter_file_path(optarg);
            }
            break;

        case 'T':
        	PlaybackHandler.httpTimeout = (uint32_t) strtoul(optarg, NULL, 10);
            printf("Setting http timeout to %u ms\n", PlaybackHandler.httpTimeout);
            break;

        case 'L':
            set_log_level(optarg);
            break;

        default:
            printf ("?? getopt returned character code 0%o ??\n", c);
            ret = -1;
        }
    }

    if (pcmAudioExportRequested)
    {
        /* Der PCM-Export liefert nur Daten, wenn exteplayer3 das jeweilige
         * Audioformat tatsaechlich selbst decodiert. Im Standard-Passthrough
         * (AAC/AC3/EAC3 etc., Default fuer die meisten IPTV-Streams) geht
         * das komprimierte Paket sonst unveraendert an die Hardware, ohne
         * dass jemals ein PCM-Frame entsteht. Deshalb erzwingt -K
         * Software-Decodierung fuer alle gaengigen Audioformate, unabhaengig
         * von individuell gesetzten Passthrough-Optionen - das ist
         * beabsichtigt, nicht optional, und wird in den Setup-Hilfetexten
         * entsprechend kommuniziert. */
        printf("PCM audio export requires software decoding, forcing it for all common audio codecs\n");
        aac_software_decoder_set(1);
        aac_latm_software_decoder_set(1);
        ac3_software_decoder_set(1);
        eac3_software_decoder_set(1);
        dts_software_decoder_set(1);
        wma_software_decoder_set(1);
        mp3_software_decoder_set(1);
        if (xcode)
        {
            printf("Audio transcoding (-Z, -X, -Y) is off: the PCM export (-K) takes the decoded audio\n");
        }
    }
    else if (xcode)
    {
        const int32_t caps = audio_transcode_caps();
        int32_t to[2] = {
            ((xcode & 8) || ((xcode & 1) && xcode_eac3)) ? 2 : ((xcode & 1) ? 1 : 0),
            ((xcode & 16) || ((xcode & 2) && xcode_eac3)) ? 2 : ((xcode & 2) ? 1 : 0)
        };
        int want_eac3 = to[0] == 2 || to[1] == 2;
        int want_dolby = to[0] || to[1];
        int i;
        for (i = 0; i < 2; ++i)
        {
            if (to[i] == 2 && !(caps & 4))
                to[i] = (caps & 1) ? 1 : 0;
            else if (to[i] == 1 && !(caps & 1))
                to[i] = 0;
        }
        if (want_eac3 && !(caps & 4))
            printf("No E-AC-3 encoder in this FFmpeg: -E, --dts-eac3 and --truehd-eac3 are ignored%s\n", (caps & 1) ? ", AC3 is used" : "");
        else if (want_dolby && !(caps & 1) && !(caps & 4))
            printf("No AC3 encoder in this FFmpeg: -Z and -X are ignored\n");
        if (to[0] && to[0] == to[1])
            printf("DTS and TrueHD will be transcoded to %s 5.1\n", to[0] == 2 ? "E-AC-3" : "AC3");
        else
        {
            if (to[0])
                printf("DTS will be transcoded to %s 5.1\n", to[0] == 2 ? "E-AC-3" : "AC3");
            if (to[1])
                printf("TrueHD will be transcoded to %s 5.1\n", to[1] == 2 ? "E-AC-3" : "AC3");
        }
        if ((xcode & 4) && !(caps & 2))
            printf("No AAC encoder in this FFmpeg: -Y is ignored\n");
        else if (xcode & 4)
            printf("HE-AAC will be transcoded to AAC-LC\n");
        dts_ac3_transcoder_set(to[0]);
        truehd_ac3_transcoder_set(to[1]);
        aac_he_transcoder_set((xcode & 4) && (caps & 2));
    }

    if (0 == ret && optind < argc)
    {
        playbackFiles->szFirstFile = map_inter_file_path(argv[optind]);
        printf("file: [%s]\n", playbackFiles->szFirstFile);
        ++optind;
    }
    else
    {
        ret = -1;
    }
    return ret;
}

/* *********************************************************************** */
/* This thread is used in init phase because ffmpeg is blocking by default */
/* *********************************************************************** */

typedef struct
{
	PlayFiles_t *playbackFiles;
	int ret;
	int init_finished;
} PlaybackInitParams_t;

static void *PlaybackInitThread(PlaybackInitParams_t *params)
{
    char threadname[17];
    strncpy(threadname, __func__, sizeof(threadname));
    threadname[16] = 0;
    prctl (PR_SET_NAME, (unsigned long)&threadname);

	params->ret = g_player->playback->Command(g_player, PLAYBACK_OPEN, params->playbackFiles);
	params->init_finished = 1;
	return NULL;
}

static void SendExtended(int trick)
{
#ifndef HAVE_KEYFRAME_TRICK
    (void)trick;
#endif
    E2iSendMsg("{\"EPLAYER3_EXTENDED\":{\"version\":%d,\"forcedonly\":1,\"xcode\":%d"
#ifdef HAVE_KEYFRAME_TRICK
               ",\"trick\":%d"
#endif
               ",\"achannel\":1,\"cover\":1,\"c_l\":1,\"seekms\":1}}\n",
               190, audio_transcode_caps()
#ifdef HAVE_KEYFRAME_TRICK
               , trick
#endif
               );
}

#ifdef HAVE_KEYFRAME_TRICK
/* the server of the input does not send the ranges asked for: the front end
 * (ServiceApp) disables winding from the next key press on */
static void TrickLost(void)
{
    SendExtended(0);
}
#endif

int main(int argc, char* argv[]) 
{
    pthread_t termThread;
    int isTermThreadStarted = 0;
    
    int audioTrackIdx = -1;
    int subtitleTrackIdx = -1;
    int pts_check_nr = 0;
    
    uint32_t linuxDvbBufferSizeMB = 0; 
    
    char argvBuff[256];
    memset(argvBuff, '\0', sizeof(argvBuff));
    int commandRetVal = -1;

    /* inform client that we can handle additional commands */
    SendExtended(1);
#ifdef HAVE_KEYFRAME_TRICK
    ffmpeg_trick_lost_cb = TrickLost;
#endif

    PlayFiles_t playbackFiles;
    memset(&playbackFiles, 0x00, sizeof(playbackFiles));

    if (0 != ParseParams(argc, argv, &playbackFiles, &audioTrackIdx, &subtitleTrackIdx, &linuxDvbBufferSizeMB))
    {
        printf("Usage: exteplayer3 filePath [-u user-agent] [-c cookies] [-h headers] [-p prio] [-a] [-d] [-w] [-l] [-s] [-i] [-C] [-T timeout] [-L desc] [-t audioTrackId] [-9 subtitleTrackId] [-x separateAudioUri] plabackUri\n");
        printf("[-b size] Linux DVB output buffer size in MB\n");
        printf("[-a 0|1|2|3] AAC software decoding - 1 bit - AAC ADTS, 2 - bit AAC LATM\n");
        printf("[-j ms] AAC PTS dejitter threshold in ms, 0 - disabled (default 60)\n");
        printf("[-y] Hold the picture at the start of a live stream until audio is buffered\n");
        printf("[-e] EAC3 software decoding\n");
        printf("[-3] AC3 software decoding\n");
        printf("[-d] DTS software decoding\n");
        printf("[-Z] [--dts-ac3] DTS transcoding to AC3 5.1 (also with -d)\n");
        printf("[-X] [--truehd-ac3] TrueHD/MLP transcoding to AC3 5.1\n");
        printf("[-E] -Z and -X transcode to E-AC-3 5.1 instead of AC3\n");
        printf("[--dts-eac3] DTS transcoding to E-AC-3 5.1, with or without -Z\n");
        printf("[--truehd-eac3] TrueHD/MLP transcoding to E-AC-3 5.1, with or without -X\n");
        printf("[-Y] [--heaac-aaclc] HE-AAC transcoding to AAC-LC (not with -a)\n");
        printf("[--audio-channel left|stereo|right] dual mono channel at start (0|1|2, default stereo; stdin am<n>)\n");
        printf("[--cover path] embedded cover written raw to path inside /tmp (message {\"cover\":{...}})\n");
        printf("[-m] MP3 software decoding\n");
        printf("[-A 0|1] disable|enable AMR software decoding\n");
        printf("[-V 0|1] disable|enable VORBIS software decoding\n");
        printf("[-U 0|1] disable|enable AMR software decoding\n");
        printf("[-w] WMA2, WMA/PRO software decoding\n");
        printf("[-l] software decoder use LPCM for injection (otherwise wav PCM will be used)\n");
        printf("[-s] software decoding as stereo [downmix]\n");
#ifdef HAVE_FLV2MPEG4_CONVERTER
        printf("[-4 0|1] - disable/enable flv2mpeg4 converter\n");
#endif
        printf("[-C] disable tracks info cache\n");
        printf("[-T] set http timeout\n");
        printf("[-L desc] description of debug level to change in format NAME:INT_VALUE\n");
        printf("[-i] play in infinity loop\n");
        printf("[-v] switch to live TS stream mode\n");
        printf("[-n 0|1|2] rtmp force protocol implementation auto(0) native/ffmpeg(1) or librtmp(2)\n");
        printf("[-o 0|1] set progressive download\n");
        printf("[-p value] nice value\n");
        printf("[-P value] select Program ID from multi-service stream\n");
        printf("[-t id] audio track ID switched on at start\n");
        printf("[-9 id] subtitle track ID switched on at start\n");
        printf("[-h headers] set custom HTTP headers \"Name: value\\r\\nName: value\\r\\n\"\n");
        printf("[-u user-agent] set custom http User-Agent header\n");
        printf("[-c cookies] set cookies - not working at now, please use -h instead\n");
        printf("[-x separateAudioUri]\n");
        printf("[-0 idx] video MPEG-DASH representation index\n");
        printf("[-1 idx] audio MPEG-DASH representation index\n");
        printf("[-5 idx] all stream MPEG-DASH cenc decryption key\n");
        printf("[-6 idx] video MPEG-DASH stream index cenc decryption key\n");
        printf("[-7 idx] audio MPEG-DASH stream index cenc decryption key\n");
        printf("[-f ffopt=ffval] any other ffmpeg option\n");
        printf("[-F path to additional file with moov atom data (used for mp4 playback in progressive download mode)\n");
        printf("[-O moov atom offset in the original file (used for mp4 playback in progressive download mode)\n");
        printf("[-S remote file size (used for mp4 playback in progressive download mode)\n");
        printf("[-G path (directory where graphic subtitles frames will be saved)\n");
        printf("[-W osd window width (width of the window used to scale graphic subtitle frame)\n");
        printf("[-H osd window height (height of the window used to scale graphic subtitle frame)\n");
        exit(1);
    }
    
    ffmpeg_av_dict_set("fake_last_subtitle", "1", 0);

    process_suburi(&playbackFiles);

    g_player = malloc(sizeof(Context_t));
    if(NULL == g_player)
    {
        printf("g_player allocate error\n");
        exit(1);
    }
    
    pthread_mutex_init(&playbackStartMtx, NULL);
    do 
    {
        int flags = 0;
        
        if (pipe(g_pfd) == -1)
            break;
        
        /* Make read and write ends of pipe nonblocking */
        if ((flags = fcntl(g_pfd[0], F_GETFL)) == -1)
            break;
        
        /* Make read end nonblocking */
        flags |= O_NONBLOCK;
        if (fcntl(g_pfd[0], F_SETFL, flags) == -1)
            break;
        
        if ((flags = fcntl(g_pfd[1], F_GETFL)) == -1)
            break;
        
        /* Make write end nonblocking */
        flags |= O_NONBLOCK;
        if (fcntl(g_pfd[1], F_SETFL, flags) == -1)
            break;
        
        if(0 == pthread_create(&termThread, NULL, TermThreadFun, NULL))
            isTermThreadStarted = 1;
    } while(0);
    
    g_player->playback    = &PlaybackHandler;
    g_player->output      = &OutputHandler;
    g_player->container   = &ContainerHandler;
    g_player->manager     = &ManagerHandler;

    // make sure to kill myself when parent dies
    prctl(PR_SET_PDEATHSIG, SIGKILL);

    SetBuffering();

    //Registrating output devices
    g_player->output->Command(g_player, OUTPUT_ADD, "audio");
    g_player->output->Command(g_player, OUTPUT_ADD, "video");
    g_player->output->Command(g_player, OUTPUT_ADD, "subtitle");
    
    //Set LINUX DVB additional write buffer size 
    if (linuxDvbBufferSizeMB)
        g_player->output->Command(g_player, OUTPUT_SET_BUFFER_SIZE, &linuxDvbBufferSizeMB);

    if (OUTPUT_AUDIO_CHANNEL_STEREO != g_audio_channel)
        SelectAudioChannel(g_audio_channel);
    
    g_player->manager->video->Command(g_player, MANAGER_REGISTER_UPDATED_TRACK_INFO, UpdateVideoTrack);
    if (strncmp(playbackFiles.szFirstFile, "rtmp", 4) && strncmp(playbackFiles.szFirstFile, "ffrtmp", 4))
    {
        g_player->playback->noprobe = 1;
    }

    /*
    PLAYBACK_OPEN can block (possibly forever) when for example network source is not available or returns invalid data and it is not possible to guess used codec (simulated using hls)
    During this state it is not possible to stop the player

    This dirty hack solves this by running PLAYBACK_OPEN in a thread and runs a very simple loop that waits only for quit command from ServiceApp.
    It is not possible to run full command loop, because we don't have enough info about stream in this state and some commands will crash.

    This is very ugly solution, but it works ...
    */

//    commandRetVal = g_player->playback->Command(g_player, PLAYBACK_OPEN, &playbackFiles);
    {
    	pthread_t itid;
    	pthread_attr_t tattr;
    	PlaybackInitParams_t params;

    	memset( &params, 0, sizeof( PlaybackInitParams_t ));
    	params.playbackFiles = &playbackFiles;
    	pthread_attr_init(&tattr);
    	pthread_attr_setdetachstate(&tattr, 1);
    	pthread_create(&itid, &tattr, (void * (*)(void *)) PlaybackInitThread, (void *) &params);

    	while( params.init_finished == 0 )
    	{
            if( NULL == ReadCommand(argvBuff, sizeof(argvBuff)-1) )
            {
                /* wait for data - max 1s */
                kbhit(1000);
                continue;
            }

            if(0 == argvBuff[0])
            {
                continue;
            }

            switch(argvBuff[0])
            {
				case 'q':
				{
					/* received stop command during init state, co just cancel init thread and quit */
			    	pthread_cancel(itid);
			    	exit(11);
				}

				default:
					break;
            }
    	}

    	commandRetVal = params.ret;
    }

    E2iSendMsg("{\"PLAYBACK_OPEN\":{\"OutputName\":\"%s\", \"file\":\"%s\", \"sts\":%d}}\n", g_player->output->Name, playbackFiles.szFirstFile, commandRetVal);
    if(commandRetVal < 0)
    {
        if(NULL != g_player)
        {
            free(g_player);
        }
        return 10;
    }
    
    {
        pthread_mutex_lock(&playbackStartMtx);
        isPlaybackStarted = 1;
        pthread_mutex_unlock(&playbackStartMtx);
        
        commandRetVal = g_player->output->Command(g_player, OUTPUT_OPEN, NULL);
        E2iSendMsg("{\"OUTPUT_OPEN\":{\"sts\":%d}}\n", commandRetVal);
        /* Kapitel bereits vor PLAYBACK_PLAY melden, damit InfoBarCueSheetSupport
         * sie beim evStart direkt ueber downloadCuesheet() sieht. */
        SendChapters();
        commandRetVal = g_player->playback->Command(g_player, PLAYBACK_PLAY, NULL);
        E2iSendMsg("{\"PLAYBACK_PLAY\":{\"sts\":%d}}\n", commandRetVal);
        
        int audioInfoSentGen = 0;

        if (g_player->playback->isPlaying)
        {
            PlaybackDieNowRegisterCallback(TerminateWakeUp);

            HandleTracks(g_player->manager->video, (PlaybackCmd_t)-1, "vc");
            HandleTracks(g_player->manager->audio, (PlaybackCmd_t)-1, "al");
            if (audioTrackIdx >= 0)
            {
                static char cmd[128] = ""; // static to not allocate on stack
                snprintf(cmd, sizeof(cmd), "ai%d\n", audioTrackIdx);
                commandRetVal = HandleTracks(g_player->manager->audio, PLAYBACK_SWITCH_AUDIO, cmd);
            }
            audioInfoSentGen = container_ffmpeg_audio_info_gen();
            HandleTracks(g_player->manager->audio, (PlaybackCmd_t)-1, "ac");
            
            
            HandleTracks(g_player->manager->subtitle, (PlaybackCmd_t)-1, "sl");
            if (subtitleTrackIdx >= 0)
            {
                static char cmd[128] = ""; // static to not allocate on stack
                snprintf(cmd, sizeof(cmd), "si%d\n", subtitleTrackIdx);
                commandRetVal = HandleTracks(g_player->manager->subtitle, PLAYBACK_SWITCH_SUBTITLE, cmd);
            }
            HandleTracks(g_player->manager->subtitle, (PlaybackCmd_t)-1, "sc");
        }

        while(g_player->playback->isPlaying && 0 == PlaybackDieNow(0))
        {
            /* Live-Kanalzahl geaendert (z.B. 0 -> 6 nach kurzem Probe oder
             * 5.1 <-> 2.0 Wechsel bei Passthrough-Sendern, skyjet18 61472a9):
             * aktualisiertes a_c ohne Rueckfrage senden. */
            int audioInfoGen = container_ffmpeg_audio_info_gen();
            if (audioInfoGen != audioInfoSentGen)
            {
                audioInfoSentGen = audioInfoGen;
                HandleTracks(g_player->manager->audio, (PlaybackCmd_t)-1, "ac");
            }

            /* we made fgets non blocking */
            if( NULL == ReadCommand(argvBuff, sizeof(argvBuff)-1) )
            {
                int eac3Restart = LinuxDvbEac3RestartState();
                int waitMs;

                if (2 == eac3Restart)
                {
                    Eac3PassthroughRestart();
                    Eac3ReseekSchedule();
                    continue;
                }
                /* wait for data - max 1s, 20 ms while a DD+ restart is close */
                waitMs = (1 == eac3Restart) ? 20 : 1000;
                if (Eac3ReseekCheck(&waitMs))
                    continue;
                kbhit(waitMs);
                continue;
            }

            if(0 == argvBuff[0])
            {
                continue;
            }

            if (eac3ReseekAt && Eac3ReseekCancelledBy(argvBuff))
            {
                eac3ReseekAt = 0;
            }
            
            switch(argvBuff[0])
            {
            case 'v':
            {
                HandleTracks(g_player->manager->video, (PlaybackCmd_t)-1, argvBuff);
            break;
            }
            case 'a': 
            {
                /* am0 left, am1 stereo, am2 right; am alone reports the selection */
                if ('m' == argvBuff[1])
                {
                    int channel = -1;
                    commandRetVal = 0;
                    if (1 == sscanf(argvBuff + 2, "%d", &channel))
                    {
                        if (channel >= OUTPUT_AUDIO_CHANNEL_LEFT && channel <= OUTPUT_AUDIO_CHANNEL_RIGHT)
                            commandRetVal = SelectAudioChannel(channel);
                        else
                            commandRetVal = -1;
                    }
                    E2iSendMsg("{\"a_m\":{\"m\":%d,\"sts\":%d}}\n", g_audio_channel, commandRetVal);
                    break;
                }
                HandleTracks(g_player->manager->audio, PLAYBACK_SWITCH_AUDIO, argvBuff);
            break;
            }
            case 's': 
            {
                /* so1: only forced cues, so0: all cues; so alone reports it */
                if ('o' == argvBuff[1])
                {
                    int on = -1;
                    commandRetVal = 0;
                    if (1 == sscanf(argvBuff + 2, "%d", &on))
                    {
                        if (0 == on || 1 == on)
                            subtitle_forced_only_set(on);
                        else
                            commandRetVal = -1;
                    }
                    E2iSendMsg("{\"s_o\":{\"o\":%d,\"sts\":%d}}\n", subtitle_forced_only_get(), commandRetVal);
                    break;
                }
                HandleTracks(g_player->manager->subtitle, PLAYBACK_SWITCH_SUBTITLE, argvBuff);
            break;
            }
            case 'q':
            {
                RAW_DEBUG_LOG("[exteplayer3] Main loop: received 'q' command, calling PLAYBACK_STOP\n");
                commandRetVal = g_player->playback->Command(g_player, PLAYBACK_STOP, NULL);
                E2iSendMsg("{\"PLAYBACK_STOP\":{\"sts\":%d}}\n", commandRetVal);
                RAW_DEBUG_LOG("[exteplayer3] Main loop: PLAYBACK_STOP command returned %d\n", commandRetVal);
                break;
            }
            case 'c':
            {
                if ('l' == argvBuff[1])
                {
                    SendChapters();
                    break;
                }
                commandRetVal = g_player->playback->Command(g_player, PLAYBACK_CONTINUE, NULL);
                E2iSendMsg("{\"PLAYBACK_CONTINUE\":{\"sts\":%d}}\n", commandRetVal);
                break;
            }
            case 'p':
            {
                commandRetVal = g_player->playback->Command(g_player, PLAYBACK_PAUSE, NULL);
                E2iSendMsg("{\"PLAYBACK_PAUSE\":{\"sts\":%d}}\n", commandRetVal);
                break;
            }
            case 'm':
            {
                int speed = 0;
                sscanf(argvBuff+1, "%d", &speed);

                commandRetVal = g_player->playback->Command(g_player, PLAYBACK_SLOWMOTION, &speed);
                E2iSendMsg("{\"PLAYBACK_SLOWMOTION\":{\"speed\":%d, \"sts\":%d}}\n", speed, commandRetVal);
                break;
            }
            case 'o':
            {
                int flags = 0;
                if( 1 == sscanf(argvBuff+1, "%d", &flags) )
                {
                    progressive_playback_set(flags);
                    E2iSendMsg("{\"PROGRESSIVE_DOWNLOAD\":{\"flags\":%d, \"sts\":0}}\n", flags);
                }
                break;
            }
            case 'f':
            {
                int speed = 0;
                sscanf(argvBuff+1, "%d", &speed);

                commandRetVal = g_player->playback->Command(g_player, PLAYBACK_FASTFORWARD, &speed);
                E2iSendMsg("{\"PLAYBACK_FASTFORWARD\":{\"speed\":%d, \"sts\":%d}}\n", speed, commandRetVal);
                break;
            }
            case 'b': 
            {
                int speed = 0;
                sscanf(argvBuff+1, "%d", &speed);

                commandRetVal = g_player->playback->Command(g_player, PLAYBACK_FASTBACKWARD, &speed);
                E2iSendMsg("{\"PLAYBACK_FASTBACKWARD\":{\"speed\":%d, \"sts\":%d}}\n", speed, commandRetVal);
                break;
            }
            case 'g':
            {
                int32_t gotoPos = 0;
                int64_t length = 0;
                int32_t lengthInt = 0;
                int64_t sec = 0;
                int64_t gotoMs = 0;
                int8_t after = ('a' == argvBuff[1]) ? 1 : 0; // a - as f, at or after the target
                int8_t force = ('f' == argvBuff[1] || after) ? 1 : 0; // f - force, c - check

                if (ParseSeekMs(argvBuff + 2, &gotoMs) > 0 || after)
                {
                    if (0 <= gotoMs || force)
                    {
                        commandRetVal = g_player->playback->Command(g_player, PLAYBACK_LENGTH, (void*)&length);
                        E2iSendMsg("{\"PLAYBACK_LENGTH\":{\"length\":%"PRId64", \"sts\":%d}}\n", length, commandRetVal);

                        if (10 <= length || force)
                        {
                            int64_t ms = gotoMs;
                            if (!force && gotoMs >= length * 1000)
                            {
                                ms = (length - 10) * 1000;
                            }
                            commandRetVal = g_player->playback->Command(g_player,
                                after ? PLAYBACK_SEEK_ABS_MS_AFTER : PLAYBACK_SEEK_ABS_MS, (void*)&ms);
                            E2iSendMsg("{\"PLAYBACK_SEEK_ABS\":{\"sec\":%"PRId64", \"ms\":%"PRId64", \"after\":%d, \"sts\":%d}}\n",
                                       ms / 1000, ms, after, commandRetVal);
                        }
                    }
                    break;
                }
                
                sscanf(argvBuff+2, "%d", &gotoPos);
                if(0 <= gotoPos || force)
                {
                    commandRetVal = g_player->playback->Command(g_player, PLAYBACK_LENGTH, (void*)&length);
                    E2iSendMsg("{\"PLAYBACK_LENGTH\":{\"length\":%"PRId64", \"sts\":%d}}\n", length, commandRetVal);

                    lengthInt = (int32_t)length;
                    if(10 <= lengthInt || force)
                    {
                        sec = gotoPos;
                        if(!force && gotoPos >= lengthInt)
                        {
                            sec = lengthInt - 10;
                        }
                        
                        commandRetVal = g_player->playback->Command(g_player, PLAYBACK_SEEK_ABS, (void*)&sec);
                        E2iSendMsg("{\"PLAYBACK_SEEK_ABS\":{\"sec\":%"PRId64", \"sts\":%d}}\n", sec, commandRetVal);
                    }
                }
                break;
            }
            case 'k': 
            {
                int32_t seek = 0;
                int64_t length = 0;
                int32_t lengthInt = 0;
                int64_t sec = 0;
                int64_t pts = 0;
                int32_t CurrentSec = 0;
                int8_t force = ('f' == argvBuff[1]) ? 1 : 0; // f - force, c - check
                
                sscanf(argvBuff+2, "%d", &seek);
                
                commandRetVal = g_player->playback->Command(g_player, PLAYBACK_PTS, &pts);
                CurrentSec = (int32_t)(pts / 90000);
                if (0 == commandRetVal)
                {
                    E2iSendMsg("{\"J\":{\"ms\":%"PRId64"}}\n", pts / 90);
                }
                if(0 == commandRetVal || force)
                {                    
                    commandRetVal = g_player->playback->Command(g_player, PLAYBACK_LENGTH, (void*)&length);
                    E2iSendMsg("{\"PLAYBACK_LENGTH\":{\"length\":%"PRId64", \"sts\":%d}}\n", length, commandRetVal);
                    
                    lengthInt = (int32_t)length;
                    if(10 <= lengthInt || force )
                    {
                        int32_t ergSec = CurrentSec + seek;
                        if(!force && 0 > ergSec)
                        {
                            sec = CurrentSec * -1; // jump to start position
                        }
                        else if(!force && ergSec >= lengthInt)
                        {
                            sec = (lengthInt - CurrentSec) - 5;
                            if(0 < sec)
                            {
                                sec = 0; // no jump we are at the end
                            }
                        }
                        else
                        {
                            sec = seek;
                        }
                    }
                    commandRetVal = g_player->playback->Command(g_player, PLAYBACK_SEEK, (void*)&sec);
                    E2iSendMsg("{\"PLAYBACK_SEEK\":{\"sec\":%"PRId64", \"sts\":%d}}\n", sec, commandRetVal);
                }
                break;
            }
            case 'l': 
            {
                int64_t length = 0;
                commandRetVal = g_player->playback->Command(g_player, PLAYBACK_LENGTH, (void*)&length);
                E2iSendMsg("{\"PLAYBACK_LENGTH\":{\"length\":%"PRId64", \"sts\":%d}}\n", length, commandRetVal);
                break;
            }
            case 'j': 
            {
                int64_t pts = 0;
                commandRetVal = g_player->playback->Command(g_player, PLAYBACK_PTS, &pts);
                if (0 == commandRetVal)
                {
                    int64_t lastPts = 0;
                    commandRetVal = 1;
                    if (g_player->container && g_player->container->selectedContainer)
                    {
                        commandRetVal = g_player->container->selectedContainer->Command(g_player->container, CONTAINER_LAST_PTS, &lastPts);
                    }
                    
                    if (0 == commandRetVal && lastPts != INVALID_PTS_VALUE)
                    {
                        E2iSendMsg("{\"J\":{\"ms\":%"PRId64",\"lms\":%"PRId64"}}\n", pts / 90, lastPts / 90);
                    }
                    else
                    {
                        E2iSendMsg("{\"J\":{\"ms\":%"PRId64"}}\n", pts / 90);
                    }
                }

                pts_check_nr++;

                if( pts_check_nr > 10 )
                {
                    pts_check_nr = 0;
                    int64_t length = 0;
                    commandRetVal = g_player->playback->Command(g_player, PLAYBACK_LENGTH, (void*)&length);
                    E2iSendMsg("{\"PLAYBACK_LENGTH\":{\"length\":%"PRId64", \"sts\":%d}}\n", length, commandRetVal);
                }

                break;
            }
            case 'i':
            {
                PlaybackHandler_t *ptrP = g_player->playback;
                if(ptrP)
                {
                    E2iSendMsg("{\"PLAYBACK_INFO\":{ \"isPlaying\":%s, \"isPaused\":%s, \"isForwarding\":%s, \"isSeeking\":%s, \"isCreationPhase\":%s,", \
                    DUMP_BOOL(ptrP->isPlaying), DUMP_BOOL(ptrP->isPaused), DUMP_BOOL(ptrP->isForwarding), DUMP_BOOL(ptrP->isSeeking), DUMP_BOOL(ptrP->isCreationPhase) );
                    E2iSendMsg("\"BackWard\":%d, \"SlowMotion\":%d, \"Speed\":%d, \"AVSync\":%d,", ptrP->BackWard, ptrP->SlowMotion, ptrP->Speed, ptrP->AVSync);
                    E2iSendMsg(" \"isVideo\":%s, \"isAudio\":%s, \"isSubtitle\":%s, \"isDvbSubtitle\":%s, \"isTeletext\":%s, \"mayWriteToFramebuffer\":%s, \"abortRequested\":%s }}\n", \
                    DUMP_BOOL(ptrP->isVideo), DUMP_BOOL(ptrP->isAudio), DUMP_BOOL(0), DUMP_BOOL(0), DUMP_BOOL(0), DUMP_BOOL(0), DUMP_BOOL(ptrP->abortRequested) );
                }
                
                break;
            }
            case 'n':
            {
                uint8_t loop = 0;
                if( '1' == argvBuff[1] || '0' == argvBuff[1] )
                {
                    PlaybackHandler_t *ptrP = g_player->playback;
                    if(ptrP)
                    {
                        ptrP->isLoopMode = '1' == argvBuff[1] ? 1 : 0;
                        E2iSendMsg("{\"N\":{ \"isLoop\":%s }}\n", DUMP_BOOL(ptrP->isLoopMode));
                    }
                }
                break;
            }
            
            default: 
            {
                break;
            }
            }
        }
        if (g_player->container && g_player->container->selectedContainer)
        {
            g_player->container->selectedContainer->Command(g_player, CONTAINER_STOP, NULL);
        }
        RAW_DEBUG_LOG("[exteplayer3] Main loop exited, calling OUTPUT_CLOSE\n");
        g_player->output->Command(g_player, OUTPUT_CLOSE, NULL);
        RAW_DEBUG_LOG("[exteplayer3] OUTPUT_CLOSE done\n");
    }
    
    if(NULL != g_player)
    {
        free(g_player);
    }
    
    if (isTermThreadStarted && 1 == write(g_pfd[1], "x", 1))
    {
        pthread_join(termThread, NULL);
    }
    
    pthread_mutex_destroy(&playbackStartMtx);
    
    close(g_pfd[0]);
    close(g_pfd[1]);
    
    RAW_DEBUG_LOG("[exteplayer3] exteplayer3 process calling exit(0)\n");
    exit(0);
}
