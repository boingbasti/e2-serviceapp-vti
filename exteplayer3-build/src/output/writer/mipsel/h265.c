/*
 * linuxdvb output/writer handling.
 *
 * konfetti 2010 based on linuxdvb.c code from libeplayer2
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

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <sys/uio.h>
#include <linux/dvb/video.h>
#include <linux/dvb/audio.h>
#include <memory.h>
#include <asm/types.h>
#include <pthread.h>
#include <errno.h>
#include <assert.h>
#include <stdint.h>
#include <poll.h>

#include "stm_ioctls.h"
#include "bcm_ioctls.h"

#include "common.h"
#include "output.h"
#include "debug.h"
#include "misc.h"
#include "pes.h"
#include "writer.h"
#include "avcc.h"

/* ***************************** */
/* Macros/Constants              */
/* ***************************** */
#define IOVEC_SIZE 1024

/* ***************************** */
/* Types                         */
/* ***************************** */

/* ***************************** */
/* Variables                     */
/* ***************************** */
static unsigned char           Head[] = {0, 0, 0, 1};
/* ITU-T H.265 PREFIX_SEI_NUT (39): alternative_transfer_characteristics (147)
 * mit preferred_transfer_characteristics = 18 (ARIB STD-B67 / HLG). */
static unsigned char           HevcHlgSei[] = {
    0x00, 0x00, 0x00, 0x01,
    0x4E, 0x01,
    0x93, 0x01, 0x12,
    0x80
};
static int                     initialHeader = 1;
static unsigned int            NalLengthBytes = 1;
static unsigned char           *CodecData     = NULL; 
static unsigned int            CodecDataLen   = 0;
static int                     resetPending = 0;
/* the extradata the parameter sets were last taken from */
static uint8_t                 *last_private_data;
static unsigned int            last_private_size;
/* ***************************** */
/* Prototypes                    */
/* ***************************** */

/* EP3_HISI_H265_TS=1, on a HiSilicon receiver only: the Annex B data right
 * after the PES header, without the zero byte in front, and the DTS in the
 * PES header, as the H.264 writer does. The DVB layer of a HiSilicon
 * Hi3798MV200 (Amiko Viper 4K V20) rejected every HEVC packet from a TS
 * source with the zero byte ("pes start byte = 0 0 0" in the kernel log, no
 * picture). Off by default: the layout of the other receivers stays. */
static int HisiAnnexBLayout(void)
{
    static int layout = -1;
    if (layout < 0)
    {
        const char *env = getenv("EP3_HISI_H265_TS");
        layout = env && env[0] == '1' && env[1] == '\0' && STB_HISILICON == GetSTBType();
    }
    return layout;
}

/* ***************************** */
/* MISC Functions                */
/* ***************************** */

static int32_t PreparCodecData(unsigned char *data, unsigned int cd_len, unsigned int *NalLength)
{
    h265_printf(10, "H265 check codec data..!\n");
    int32_t ret = -100;

    if (data)
    {
        unsigned char tmp[4096];
        AnnexBSets_t sets = {.buf = tmp, .size = sizeof(tmp)};
        unsigned int tmp_len = 0;

        h265_printf(10, "H265 have codec data..!\n");

        if (cd_len > 3 && (data[0] || data[1] || data[2] > 1))
        {
            if (cd_len > 22)
            {
                int i;
                if (data[0] != 0) 
                {
                    h265_printf(10, "Unsupported extra data version %d, decoding may fail\n", (int)data[0]);
                }
                
                *NalLength = (data[21] & 3) + 1;
                int num_param_sets = data[22];
                int pos = 23;
                for (i = 0; i < num_param_sets; i++)
                {
                    int j;
                    if (pos + 3 > cd_len) 
                    {
                        h265_printf(10, "Buffer underrun in extra header (%d >= %u)\n", pos + 3, cd_len);
                        break;
                    }
                    // ignore flags + NAL type (1 byte)
                    int nal_type = data[pos] & 0x3f;
                    int nal_count = data[pos + 1] << 8 | data[pos + 2];
                    pos += 3;
                    for (j = 0; j < nal_count; j++)
                    {
                        /* a cut array: the arrays after it cannot be found */
                        if (pos + 2 > cd_len)
                        {
                            h265_printf(10, "Buffer underrun in extra nal header (%d >= %u)\n", pos + 2, cd_len);
                            pos = cd_len;
                            break;
                        }
                        int nal_size = data[pos] << 8 | data[pos + 1];
                        pos += 2;
                        if (pos + nal_size > cd_len)
                        {
                            h265_printf(10, "Buffer underrun in extra nal (%d >= %u)\n", pos + 2 + nal_size, cd_len);
                            pos = cd_len;
                            break;
                        }
                        /* use only VPS, SPS, PPS nals, each once and without
                         * trailing zeros, see AnnexBSetsAppend() */
                        if ((nal_type == 0x20 || nal_type == 0x21 || nal_type == 0x22) &&
                            AnnexBSetsAppend(&sets, data + pos, nal_size) < 0)
                        {
                            h264_err("Ignoring nal as tmp buffer is too small tmp_len + nal = %u\n", sets.len + 4 + nal_size);
                        }
                        pos += nal_size;
                    }
                }
                tmp_len = sets.len;

                /* no VPS, SPS or PPS (they come in-band): empty codec data,
                 * not a malloc(0) that may give NULL and drop the frame */
                CodecData = malloc(tmp_len ? tmp_len : 1);
                if (!CodecData)
                {
                    h264_err("allocating codec data failed\n");
                    return ret;
                }
                memcpy(CodecData, tmp, tmp_len);
                CodecDataLen = tmp_len;
            }
        }
    }
    else
    {
        *NalLength = 0;
    }
    
    return ret;
}

/* An Annex B start code at the start of the data: 00 00 01 or 00 00 00 01. */
static int HasStartCode(const uint8_t *data, unsigned int size)
{
    return (size > 2 && !data[0] && !data[1] && data[2] == 1) ||
           (size > 3 && !data[0] && !data[1] && !data[2] && data[3] == 1);
}

/* A VPS, SPS or PPS behind one of the start codes of an Annex B packet. */
static int HasParameterSets(const uint8_t *data, unsigned int size)
{
    unsigned int i;
    for (i = 0; i + 3 < size; i++)
    {
        if (!data[i] && !data[i + 1] && data[i + 2] == 1)
        {
            int type = (data[i + 3] >> 1) & 0x3f;
            if (type == 32 || type == 33 || type == 34)
            {
                return 1;
            }
        }
    }
    return 0;
}

/* Prueft eine PREFIX_SEI_NUT (Typ 39) knapp auf das Muster 93 01
 * (payloadType 147, payloadSize 1), um doppelte SEI-147-Injektion zu vermeiden. */
static int SeiNalHasHlg147(const uint8_t *nal, unsigned int len)
{
    unsigned int i;
    if (len < 4 || ((nal[0] >> 1) & 0x3f) != 39)
    {
        return 0;
    }
    for (i = 2; i + 1 < len; i++)
    {
        if (nal[i] == 0x93 && nal[i + 1] == 0x01)
        {
            return 1;
        }
    }
    return 0;
}

/* Sucht im Annex-B-Paket die Einfuegeposition vor der ersten VCL-NAL (< 32),
 * sofern ein Keyframe (NAL 16..21) enthalten ist und noch keine SEI 147 da ist.
 * Rueckgabe: Byte-Offset ab data[0] oder -1, wenn nichts eingefuegt werden soll. */
static int AnnexBFindHlgInsertPos(const uint8_t *data, unsigned int size)
{
    int hasSei147 = 0;
    int prevSeiStart = -1;
    unsigned int i;

    for (i = 0; i + 3 < size; i++)
    {
        if (!data[i] && !data[i + 1] && data[i + 2] == 1)
        {
            unsigned int scStart = (i > 0 && data[i - 1] == 0) ? (i - 1) : i;
            unsigned int nalStart = i + 3;
            int nalType = (data[nalStart] >> 1) & 0x3f;

            if (prevSeiStart >= 0 && scStart > (unsigned int)prevSeiStart)
            {
                if (SeiNalHasHlg147(data + prevSeiStart, scStart - (unsigned int)prevSeiStart))
                {
                    hasSei147 = 1;
                }
                prevSeiStart = -1;
            }

            if (nalType < 32)
            {
                if (nalType >= 16 && nalType <= 21 && !hasSei147)
                {
                    return (int)scStart;
                }
                return -1;
            }
            if (nalType == 39)
            {
                prevSeiStart = (int)nalStart;
            }
            i = nalStart;
        }
    }
    return -1;
}

/* Prueft im hvcC-Paket (laengenpraefigiert), ob ein Keyframe ohne vorhandene
 * SEI 147 vorliegt. */
static int HvccNeedsHlgSei(const uint8_t *data, unsigned int len, unsigned int nalLenBytes)
{
    int hasKey = 0;
    int hasSei147 = 0;
    unsigned int pos = 0;

    if (nalLenBytes == 0 || nalLenBytes > 4)
    {
        return 0;
    }
    while (pos + nalLenBytes < len)
    {
        unsigned int packLen = 0;
        unsigned int i;
        for (i = 0; i < nalLenBytes; i++, pos++)
        {
            packLen = (packLen << 8) | data[pos];
        }
        if (packLen > len - pos)
        {
            packLen = len - pos;
        }
        if (packLen > 0)
        {
            int nalType = (data[pos] >> 1) & 0x3f;
            if (nalType >= 16 && nalType <= 21)
            {
                hasKey = 1;
            }
            else if (nalType == 39 && SeiNalHasHlg147(data + pos, packLen))
            {
                hasSei147 = 1;
            }
        }
        pos += packLen;
    }
    return hasKey && !hasSei147;
}

/* reset() wird vom Command-Thread aufgerufen, waehrend der Demuxer-Thread
 * sich in writeData() befinden kann: hinterlaesst nur eine Anforderung, die
 * naechste writeData() nimmt sie entgegen. */
static int reset()
{
    __atomic_store_n(&resetPending, 1, __ATOMIC_RELEASE);
    return 0;
}

static int writeData(void* _call)
{
    WriterAVCallData_t* call = (WriterAVCallData_t*) _call;

    unsigned char           PesHeader[PES_MAX_HEADER_SIZE];
    unsigned long long int  VideoPts;
    unsigned int            TimeDelta;
    unsigned int            TimeScale;
    int                     len = 0;
    int ic = 0;
    int ts;
    struct iovec iov[IOVEC_SIZE];
    h265_printf(20, "\n");

    if (call == NULL)
    {
        h264_err("call data is NULL...\n");
        return 0;
    }

    TimeDelta = call->FrameRate;
    TimeScale = call->FrameScale;
    VideoPts  = call->Pts;
    
    h265_printf(20, "VideoPts %llu - %u %u\n", call->Pts, TimeDelta, TimeScale);

    if ((call->data == NULL) || (call->len == 0))
    {
        h264_err("NULL Data. ignoring...\n");
        return 0;
    }

    if (call->fd < 0)
    {
        h264_err("file pointer < 0. ignoring ...\n");
        return 0;
    }

    if (__atomic_exchange_n(&resetPending, 0, __ATOMIC_ACQ_REL))
    {
        initialHeader = 1;
    }

    /* eine Groesse ohne Puffer ist ebenfalls keine Codec-Daten */
    if (call->private_data == NULL)
    {
        call->private_size = 0;
    }

    /* Neue Parameter-Sets ohne Codec-Wechsel (z.B. eine andere Repraesentation
     * eines adaptiven Streams): wie bei H.264 vor dem naechsten Bild nachreichen. */
    if (call->private_size &&
        (last_private_size != call->private_size ||
         memcmp(last_private_data, call->private_data, call->private_size)))
    {
        uint8_t *copy = malloc(call->private_size);
        if (!copy)
        {
            h264_err("allocating codec data failed\n");
            return -1;
        }
        memcpy(copy, call->private_data, call->private_size);
        free(last_private_data);
        last_private_data = copy;
        last_private_size = call->private_size;
        initialHeader = 1;
    }
    
    h265_printf(10, "H265 private_size: %u\n", call->private_size);
    h265_printf(10, "H265 private_data: %X %X %X %X %X %X\n",
        call->private_size > 0 ? call->private_data[0] : 0,
        call->private_size > 1 ? call->private_data[1] : 0,
        call->private_size > 2 ? call->private_data[2] : 0,
        call->private_size > 3 ? call->private_data[3] : 0,
        call->private_size > 4 ? call->private_data[4] : 0,
        call->private_size > 5 ? call->private_data[5] : 0 );

    h265_printf(10, "H265 len: %u\n", call->len);
    h265_printf(10, "H265 data: %X %X %X %X %X %X\n",
        call->len > 0 ? call->data[0] : 0,
        call->len > 1 ? call->data[1] : 0,
        call->len > 2 ? call->data[2] : 0,
        call->len > 3 ? call->data[3] : 0,
        call->len > 4 ? call->data[4] : 0,
        call->len > 5 ? call->data[5] : 0 );

    /* Annex B: from a TS container (InfoFlags), with Annex B extradata, or
     * without any extradata and a start code at the start of the packet
     * (raw .hevc, RTSP, AVI and other containers without the TS flag). */
    ts = (call->InfoFlags & WRITER_INFO_TS_CONTAINER) &&
         (call->private_size == 0 || HasStartCode(call->private_data, call->private_size));
    if (ts || HasStartCode(call->private_data, call->private_size) ||
        (call->private_size == 0 && CodecData == NULL && HasStartCode(call->data, call->len)))
    {
        h265_printf(10, "H265 simple inject method!\n");
        uint32_t FakeStartCode = (call->Version << 8) | PES_VERSION_FAKE_START_CODE;
        const int hisi = HisiAnnexBLayout();
        int hlgInsertPos = (call->InfoFlags & WRITER_INFO_HLG_SEI)
            ? AnnexBFindHlgInsertPos(call->data, call->len)
            : -1;

        iov[ic++].iov_base = PesHeader;

        if (!hisi)
        {
            iov[ic].iov_base = "";
            iov[ic++].iov_len = 1;
        }

        /* Outside TS the parameter sets can be in the extradata only (the
         * sprop sets of RTSP): send them once, unless the packet has its own. */
        if (!ts && initialHeader && call->private_size &&
            !HasParameterSets(call->data, call->len))
        {
            iov[ic].iov_base  = call->private_data;
            iov[ic++].iov_len = call->private_size;
        }
        initialHeader = 0;

        if (hlgInsertPos >= 0)
        {
            if (hlgInsertPos > 0)
            {
                iov[ic].iov_base  = call->data;
                iov[ic++].iov_len = (size_t)hlgInsertPos;
            }
            iov[ic].iov_base  = HevcHlgSei;
            iov[ic++].iov_len = sizeof(HevcHlgSei);
            iov[ic].iov_base  = call->data + hlgInsertPos;
            iov[ic++].iov_len = call->len - (size_t)hlgInsertPos;
        }
        else
        {
            iov[ic].iov_base  = call->data;
            iov[ic++].iov_len = call->len;
        }
        
        iov[0].iov_len = hisi
            ? InsertPesHeaderWithDts(PesHeader, -1, MPEG_VIDEO_PES_START_CODE, VideoPts, call->Dts, FakeStartCode)
            : InsertPesHeader(PesHeader, -1, MPEG_VIDEO_PES_START_CODE, VideoPts, FakeStartCode);

        return call->WriteV(call->fd, iov, ic);
    }

    uint32_t PacketLength = 0;
    
    ic = 0;
    iov[ic++].iov_base = PesHeader;
    
    if (initialHeader)
    {
        if (CodecData)
        {
            free(CodecData);
            CodecData = NULL;
        }
        
        uint8_t  *private_data = call->private_data;
        uint32_t  private_size = call->private_size;
    
        PreparCodecData(private_data, private_size, &NalLengthBytes);
        
        if (CodecData != NULL)
        {
            if (CodecDataLen)
            {
                iov[ic].iov_base  = CodecData;
                iov[ic++].iov_len = CodecDataLen;
                PacketLength     += CodecDataLen;
            }
            initialHeader = 0;
        }
    }

    if (CodecData != NULL)
    {
        int needHlgSei = (call->InfoFlags & WRITER_INFO_HLG_SEI)
            ? HvccNeedsHlgSei(call->data, call->len, NalLengthBytes)
            : 0;
        uint32_t pos = 0;
        do
        {
            if (ic + (needHlgSei ? 3 : 2) > IOVEC_SIZE)
            {
                /* the whole access unit or nothing, as in the H.264 writer */
                h264_err(">> Drop data due to ic overflow\n");
                return -1;
            }
            
            uint32_t pack_len = 0;
            uint32_t i = 0;
            if (call->len - pos < NalLengthBytes)
            {
                h264_err("packet too short for a NAL length [%u]\n", call->len);
                break;
            }
            for (i = 0; i < NalLengthBytes; i++, pos++)
            {
                pack_len <<= 8;
                pack_len += call->data[pos];
            }
            
            if ( pack_len > call->len - pos )
            {
                pack_len = call->len - pos;
            }

            if (needHlgSei && pack_len > 0 && ((call->data[pos] >> 1) & 0x3f) < 32)
            {
                iov[ic].iov_base  = HevcHlgSei;
                iov[ic++].iov_len = sizeof(HevcHlgSei);
                PacketLength     += sizeof(HevcHlgSei);
                needHlgSei        = 0;
            }
            
            iov[ic].iov_base  = Head;
            iov[ic++].iov_len = sizeof(Head);
            PacketLength += sizeof(Head);
            
            iov[ic].iov_base  = call->data + pos;
            iov[ic++].iov_len = pack_len;
            PacketLength     += pack_len;
    
            pos += pack_len;
            
        } while ((pos + NalLengthBytes) < call->len);
        
        h265_printf (10, "<<<< PacketLength [%u]\n", PacketLength);
        iov[0].iov_len = InsertPesHeader(PesHeader, -1, MPEG_VIDEO_PES_START_CODE, VideoPts, 0);
        
        len = call->WriteV(call->fd, iov, ic);
        PacketLength += iov[0].iov_len;
        if (PacketLength != len)
        {
            h264_err("<<<< not all data have been written [%d/%u]\n", len, PacketLength);
        }
    }

    h265_printf (10, "< len %d\n", len);
    return len;
}

static int writeReverseData(void* _call)
{
    return 0;
}
/* ***************************** */
/* Writer  Definition            */
/* ***************************** */

static WriterCaps_t caps = {
    "h265",
    eVideo,
    "V_HEVC",
    -1,
    STREAMTYPE_MPEG4_H265,
    CT_H265
};

struct Writer_s WriterVideoH265 = {
    &reset,
    &writeData,
    &writeReverseData,
    &caps
};
