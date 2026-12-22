/*
 * linuxdvb output/writer handling.
 *
 * konfetti 2010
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
#include <errno.h>
#include <pthread.h>

#include "misc.h"
#include "writer.h"
#include "common.h"
#include "debug.h"

/* ***************************** */
/* Makros/Constants              */
/* ***************************** */
#define getDVBMutex(pmtx) do { if (pmtx) pthread_mutex_lock(pmtx);} while(false);
#define releaseDVBMutex(pmtx) do { if (pmtx) pthread_mutex_unlock(pmtx);} while(false);

/* ***************************** */
/* Types                         */
/* ***************************** */
typedef enum {
    DVB_STS_UNKNOWN, 
    DVB_STS_SEEK, 
    DVB_STS_PAUSE, 
    DVB_STS_EXIT
} DVBState_t; 

/* ***************************** */
/* Varaibles                     */
/* ***************************** */

static Writer_t * AvailableWriter[] = {
    &WriterAudioAAC,
    &WriterAudioAACLATM,
    &WriterAudioAACPLUS,
    &WriterAudioAC3,
    &WriterAudioEAC3,
    &WriterAudioMP3,
    &WriterAudioMPEGL3,
    &WriterAudioPCM,
    &WriterAudioIPCM,
    &WriterAudioLPCM,
    &WriterAudioDTS,
    &WriterAudioWMA,
    &WriterAudioWMAPRO,
    &WriterAudioOPUS,
    &WriterAudioVORBIS,

    &WriterVideoH264,
    &WriterVideoH265,
    &WriterVideoH263,
    &WriterVideoMPEG4,
    &WriterVideoMPEG2,
    &WriterVideoMPEG1,
    &WriterVideoVC1,
    &WriterVideoDIVX3,
    &WriterVideoVP6,
    &WriterVideoVP8,
    &WriterVideoVP9,
    &WriterVideoFLV,
    &WriterVideoWMV,
    &WriterVideoMJPEG,
    &WriterVideoRV40,
    &WriterVideoRV30,
    &WriterVideoAVS2,
    NULL
};

/* ***************************** */
/* Prototypes                    */
/* ***************************** */

/* ***************************** */
/*  Functions                    */
/* ***************************** */
ssize_t WriteWithRetry(Context_t *context, int pipefd, int fd, void *pDVBMtx, const void *buf, int size)
{
    fd_set rfds;
    fd_set wfds;

    ssize_t ret;
    int retval = -1;
    int maxFd = pipefd > fd ? pipefd : fd;
    struct timeval tv;

    while(size > 0 && 0 == PlaybackDieNow(0) && !context->playback->isSeeking && !LinuxDvbAudioWriteQuiescing(fd))
    {
        FD_ZERO(&rfds);
        FD_ZERO(&wfds);

        FD_SET(pipefd, &rfds);
        FD_SET(fd, &wfds);

        /* When we PAUSE LINUX DVB outputs buffers, then audio/video buffers 
         * will continue to be filled. Unfortunately, in such case after resume 
         * select() will never return with fd set - bug in DVB drivers?
         * There are to workarounds possible:
         *   1. write to pipe at resume to return from select() immediately
         *   2. make timeout select(), limit max time spend in the select()
         *      to for example 0,1s 
         *   (at now first workaround is used)
         */
        //tv.tv_sec = 0;
        //tv.tv_usec = 100000; // 100ms
        
        retval = select(maxFd + 1, &rfds, &wfds, NULL, NULL); //&tv);
        if (retval < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            writer_err("select failed: %s\n", strerror(errno));
            return -1;
        }
        
        //if (retval == 0)
        //{
        //    //printf("RETURN FROM SELECT DUE TO TIMEOUT\n");
        //    continue;
        //}
        
        if(FD_ISSET(pipefd, &rfds))
        {
            FlushPipe(pipefd);
            //printf("RETURN FROM SELECT DUE TO pipefd SET\n");
            continue;
        }
        
        if(FD_ISSET(fd, &wfds))
        {
            if (!LinuxDvbAudioWriteTryEnter(fd))
            {
                return 0;
            }
            ret = write(fd, buf, size);
            int saved_errno = errno;
            LinuxDvbAudioWriteLeave(fd);
            errno = saved_errno;
            if (ret < 0)
            {
                if (errno == EINTR || errno == EAGAIN)
                {
                    continue;
                }
                writer_err("write failed: %s\n", strerror(errno));
                return -1;
            }
            else if (ret == 0)
            {
                // printf("This should not happen. Select return fd ready to write, but write return 0, errno [%d]\n", errno);
                // wait 10ms before next try
                tv.tv_sec = 0;
                tv.tv_usec = 10000; // 10ms
                retval = select(pipefd + 1, &rfds, NULL, NULL, &tv);
                if (retval)
                    FlushPipe(pipefd);
                continue;
            }
            
            size -= ret;
            buf += ret;
        }
    }
    return 0;
}

ssize_t write_with_retry(int fd, const void *buf, int size)
{
    ssize_t ret;
    int retval = 0;
    while(size > 0 && 0 == PlaybackDieNow(0))
    {
        ret = write(fd, buf, size);
        if (ret < 0)
        {
            switch(errno)
            {
                case EINTR:
                case EAGAIN:
                    usleep(1000);
                    continue;
                default:
                    retval = -3;
                    break;
            }
            if (retval < 0)
            {
                break;
            }
        }
            
        if (ret < 0)
        {
            return ret;
        }
        
        size -= ret;
        buf += ret;
        
        if(size > 0)
        {
            if( usleep(1000) )
            {
                writer_err("usleep error \n");
            }
        }
    }
    return 0;
}

/* TEMP-DIAGNOSE: H264-Bildstoerungs-Untersuchung. Frueher rief diese Funktion fuer
 * JEDES einzelne iovec-Element (PES-Header, dann pro NAL ein 4-Byte-Startcode plus
 * die eigentlichen Slice-Daten, oft 10-20 Elemente pro Frame) einen eigenen
 * write_with_retry()-Aufruf auf. write_with_retry() schlaeft bei jedem
 * unvollstaendigen Schreibversuch 1ms, bevor es den Rest erneut versucht - bei
 * vielen kleinen Elementen (v.a. die 4-Byte-Startcodes) kann sich das mehrfach pro
 * Frame aufsummieren und bei hoher Framerate (59,94fps = ~16,7ms Budget/Frame) das
 * Zeitbudget sprengen. Testweise auf den echten writev()-Syscall umgestellt (ein
 * einziger Aufruf statt vieler kleiner), Kernel/Treiber setzt die Scatter-Gather-
 * Liste selbst zusammen, kein manuelles memcpy in einen Zwischenpuffer noetig. */
#define WRITEV_RETRY_MAX_IOV 128

ssize_t writev_with_retry(int fd, const struct iovec *iov, int ic)
{
    if (ic <= 0)
    {
        return 0;
    }

    struct iovec local_iov[WRITEV_RETRY_MAX_IOV];
    int n = ic > WRITEV_RETRY_MAX_IOV ? WRITEV_RETRY_MAX_IOV : ic;
    int i;
    ssize_t total_size = 0;
    for (i = 0; i < n; ++i)
    {
        local_iov[i] = iov[i];
        total_size += iov[i].iov_len;
    }
    if (total_size <= 0)
    {
        return 0;
    }

    int start = 0;
    while (start < n && 0 == PlaybackDieNow(0))
    {
        ssize_t ret = writev(fd, &local_iov[start], n - start);
        if (ret < 0)
        {
            switch (errno)
            {
                case EINTR:
                case EAGAIN:
                    usleep(1000);
                    continue;
                default:
                    return -1;
            }
        }
        if (ret == 0)
        {
            usleep(1000);
            continue;
        }

        /* Bei Teil-Writes vollstaendig konsumierte Elemente ueberspringen und das
         * naechste Element um den Rest verkuerzen, bevor erneut versucht wird. */
        while (start < n && (size_t)ret >= local_iov[start].iov_len)
        {
            ret -= local_iov[start].iov_len;
            start++;
        }
        if (start < n && ret > 0)
        {
            local_iov[start].iov_base = (uint8_t *)local_iov[start].iov_base + ret;
            local_iov[start].iov_len -= (size_t)ret;
        }
    }
    return total_size;
}

Writer_t* getWriter(char* encoding)
{
    int i;

    for (i = 0; AvailableWriter[i] != NULL; i++)
    {
        if (strcmp(AvailableWriter[i]->caps->textEncoding, encoding) == 0)
        {
            writer_printf(50, "%s: found writer \"%s\" for \"%s\"\n", __func__, AvailableWriter[i]->caps->name, encoding);
            return AvailableWriter[i];
        }
    }

    writer_printf(1, "%s: no writer found for \"%s\"\n", __func__, encoding);

    return NULL;
}

Writer_t* getDefaultVideoWriter()
{
    int i;

    for (i = 0; AvailableWriter[i] != NULL; i++)
    {
        if (strcmp(AvailableWriter[i]->caps->textEncoding, "V_MPEG2") == 0)
        {
            writer_printf(50, "%s: found writer \"%s\"\n", __func__, AvailableWriter[i]->caps->name);
            return AvailableWriter[i];
        }
    }

    writer_printf(1, "%s: no writer found\n", __func__);

    return NULL;
}

Writer_t* getDefaultAudioWriter()
{
    int i;

    for (i = 0; AvailableWriter[i] != NULL; i++)
    {
        if (strcmp(AvailableWriter[i]->caps->textEncoding, "A_MP3") == 0)
        {
            writer_printf(50, "%s: found writer \"%s\"\n", __func__, AvailableWriter[i]->caps->name);
            return AvailableWriter[i];
        }
    }

    writer_printf(1, "%s: no writer found\n", __func__);

    return NULL;
}

