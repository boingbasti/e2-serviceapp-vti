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

#include "debug.h"
#include "common.h"
#include "output.h"
#include "debug.h"
#include "misc.h"
#include "pes.h"
#include "writer.h"

/* ***************************** */
/* Makros/Constants              */
/* ***************************** */
#define IOVEC_SIZE                                      128

/* ***************************** */
/* Types                         */
/* ***************************** */

/* ***************************** */
/* Varaibles                     */
/* ***************************** */
static unsigned char           Head[] = {0, 0, 0, 1};
static int                     initialHeader = 1;
static unsigned int            NalLengthBytes = 1;
static unsigned char           *CodecData     = NULL; 
static unsigned int            CodecDataLen   = 0;
static int                     avc3 = 0;
static int                     sps_pps_in_stream = 0;
/* ***************************** */
/* Prototypes                    */
/* ***************************** */

/* ***************************** */
/* MISC Functions                */
/* ***************************** */

// Please see: https://bugzilla.mozilla.org/show_bug.cgi?id=1105771
static int32_t UpdateExtraData(uint8_t **ppExtraData, uint32_t *pExtraDataSize, uint8_t *pData, uint32_t dataSize)
{
    uint8_t *aExtraData = *ppExtraData;
    
    if (aExtraData[0] != 1 || !pData) {
        // Not AVCC or nothing to update with.
        return -1;
    }
    
    int32_t nalsize = (aExtraData[4] & 3) + 1;
    
    uint8_t sps[256];
    uint8_t spsIdx = 0;
    
    uint8_t numSps = 0;
    
    uint8_t pps[256];
    uint8_t ppsIdx = 0;
    
    uint8_t numPps = 0;

    if(nalsize != 4)
    {
        return -1;
    }
    
    // Find SPS and PPS NALUs in AVCC data
    uint8_t *d = pData;
    while (d + 4 < pData + dataSize)
    {
        uint32_t nalLen = ReadUint32(d);
        if (nalLen > (uint32_t)(pData + dataSize - d - 4))
        {
            h264_err("NAL length %u beyond the packet\n", nalLen);
            return -1;
        }

        uint8_t nalType = d[4] & 0x1f;
        if (nalType == 7) 
        { /* SPS */
        
            // 16 bits size
            sps[spsIdx++] = (uint8_t)(0xFF & (nalLen >> 8));
            sps[spsIdx++] = (uint8_t)(0xFF & nalLen);
            
            if (spsIdx + nalLen >= sizeof(sps))
            {
                h264_err("SPS no free space to copy...\n");
                return -1;
            }
            memcpy(&(sps[spsIdx]), d + 4, nalLen);
            spsIdx += nalLen;
            
            numSps += 1;
            
            h264_printf(10, "SPS len[%u]...\n", nalLen);
        } 
        else if (nalType == 8)
        { /* PPS */

            // 16 bits size
            pps[ppsIdx++] = (uint8_t)(0xFF & (nalLen >> 8));
            pps[ppsIdx++] = (uint8_t)(0xFF & nalLen);
            
            if (ppsIdx + nalLen >= sizeof(sps))
            {
                h264_err("PPS not free space to copy...\n");
                return -1;
            }
            memcpy(&(pps[ppsIdx]), d + 4, nalLen);
            ppsIdx += nalLen;
            
            numPps += 1;
            
            h264_printf(10, "PPS len[%u]...\n", nalLen);
        }
        d += 4 + nalLen;
    }
    uint32_t idx = 0;
    *ppExtraData = malloc(7 + spsIdx + ppsIdx);
    aExtraData = *ppExtraData;
    aExtraData[idx++] = 0x1;            // version
    aExtraData[idx++] = sps[3];         // profile
    aExtraData[idx++] = sps[4];         // profile compat
    aExtraData[idx++] = sps[5];         // level
    aExtraData[idx++] = 0xff;           // nal size - 1
    
    aExtraData[idx++] = 0xe0 | numSps;
    if (numSps)
    {
        memcpy(&(aExtraData[idx]), sps, spsIdx);
        idx += spsIdx;
    }
    
    aExtraData[idx++] = numPps;
    if (numPps)
    {
        memcpy(&(aExtraData[idx]), pps, ppsIdx);
        idx += ppsIdx;
    }
    
    h264_printf(10, "aExtraData len[%u]...\n", idx);
    *pExtraDataSize = idx;
    return 0;
}

#define AVCC_TMP_SIZE 2048

/* Loggt Profil/Level eines SPS. Kein Downgrade auf Level 4.1 mehr: ein zu
 * niedrig gemeldeter Level laesst den Decoder mit zu wenig Makroblock-
 * Durchsatz/Puffer planen, obwohl der echte Bildinhalt mehr braucht - das
 * verursacht sichtbare Bildstoerungen bei Level->4.1-Material (z.B.
 * 1080p60), waehrend der Broadcom-Decoder Level 4.2 nachweislich korrekt
 * verarbeitet (per GstPlayer-Vergleichstest bestaetigt). Echten Level
 * unveraendert lassen. */
static void LogSpsProfileAndLevel(const unsigned char *sps, unsigned int len)
{
    static const uint8_t profile_num[] = { 66, 77, 88, 100 };
    static const char *const profile_str[] = { "baseline", "main", "extended", "high" };

    if (len < 4 || sps[0] != 0x67)
    {
        return;
    }
    for (unsigned int i = 0; i < 4; ++i)
    {
        if (sps[1] == profile_num[i])
        {
            uint8_t level_org = sps[3];
            h264_printf(10, "H264 %s profile@%d.%d", profile_str[i], level_org / 10, level_org % 10);
            return;
        }
    }
}

/* Haengt "count" Parametersaetze (2-Byte-Laenge + Daten je Eintrag) aus dem
 * avcC-Header mit Annex-B-Startcode an "out" an. 0 bei Erfolg, -1 wenn die
 * Daten abgeschnitten sind oder der Ausgabepuffer nicht reicht. */
static int AppendParamSets(const unsigned char *data, unsigned int cd_len, unsigned int *cd_pos,
                            unsigned int count, unsigned char *out, unsigned int *out_len, int is_sps)
{
    for (unsigned int n = 0; n < count; ++n)
    {
        unsigned int pos = *cd_pos;
        unsigned int len;

        if (cd_len < pos + 2)
        {
            return -1;
        }
        len = (data[pos] << 8) | data[pos + 1];
        pos += 2;
        if (cd_len < pos + len || *out_len + sizeof(Head) + len > AVCC_TMP_SIZE)
        {
            return -1;
        }

        memcpy(out + *out_len, Head, sizeof(Head));
        *out_len += sizeof(Head);
        memcpy(out + *out_len, data + pos, len);
        if (is_sps)
        {
            LogSpsProfileAndLevel(out + *out_len, len);
        }
        *out_len += len;
        *cd_pos = pos + len;
    }
    return 0;
}

static int32_t PreparCodecData(unsigned char *data, unsigned int cd_len, unsigned int *NalLength)
{
    unsigned char tmp[AVCC_TMP_SIZE];
    unsigned int tmp_len = 0;
    unsigned int cd_pos = 6;
    unsigned int num_sps = 0;
    unsigned int num_pps = 0;
    int32_t ret = 0;

    h264_printf(10, "H264 check codec data..!\n");
    if (!data)
    {
        *NalLength = 0;
        return -100;
    }
    h264_printf(10, "H264 have codec data..!\n");
    if (cd_len <= 7)
    {
        h264_printf(10, "codec_data too short(1)");
        return -1;
    }
    if (data[0] != 1)
    {
        h264_printf(10, "wrong avcC version %d!", data[0]);
        return -100;
    }

    /* Alle SPS und alle PPS aus avcC uebernehmen, nicht nur die ersten.
     * Manche Live-Streams nutzen ein zweites PPS (z.B. gewichtete
     * Bi-Praediktion fuer B-Slices bei Helligkeitswechseln) und wiederholen
     * es nie im Stream selbst - ohne es fehlt dem Hardware-Decoder ein
     * Parametersatz, was auf Broadcom-Boxen zu Bildstoerungen fuehrt. Bei
     * Streams mit nur 1 SPS/1 PPS ist die Ausgabe bitgenau wie vorher. */
    num_sps = data[5] & 0x1f;
    if (AppendParamSets(data, cd_len, &cd_pos, num_sps, tmp, &tmp_len, 1) != 0)
    {
        h264_printf(10, "codec_data too short(2)");
        ret = -2;
    }
    else if (cd_len < cd_pos + 1)
    {
        h264_printf(10, "codec_data too short(3)");
        ret = -3;
    }
    else
    {
        num_pps = data[cd_pos];
        cd_pos += 1;
        if (AppendParamSets(data, cd_len, &cd_pos, num_pps, tmp, &tmp_len, 0) != 0)
        {
            h264_printf(10, "codec_data too short(4)");
            ret = -4;
        }
        else if (num_sps == 0 || num_pps == 0)
        {
            h264_printf(10, "codec_data without SPS/PPS");
            ret = -3;
        }
    }

    if (ret == 0)
    {
        CodecData = malloc(tmp_len);
        memcpy(CodecData, tmp, tmp_len);
        CodecDataLen = tmp_len;
        *NalLength = (data[4] & 0x03) + 1;
        h264_printf(10, "H264 codec data: %u SPS, %u PPS, %u bytes", num_sps, num_pps, tmp_len);
    }
    return ret;
}

static int reset()
{
    initialHeader = 1;
    avc3 = 0;
    sps_pps_in_stream = 0;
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
    struct iovec iov[IOVEC_SIZE];
    h264_printf(20, "\n");

    if (call == NULL)
    {
        h264_err("call data is NULL...\n");
        return 0;
    }

    TimeDelta = call->FrameRate;
    TimeScale = call->FrameScale;
    VideoPts  = call->Pts;
    
    h264_printf(20, "VideoPts %lld - %d %d\n", call->Pts, TimeDelta, TimeScale);

    if ((call->data == NULL) || (call->len <= 0))
    {
        h264_err("NULL Data. ignoring...\n");
        return 0;
    }

    if (call->fd < 0)
    {
        h264_err("file pointer < 0. ignoring ...\n");
        return 0;
    }

    /* AnnexA */
    if( !avc3 && ((NULL != call->private_data && 1 < call->private_size && 0 == call->private_data[0]) ||
        (call->len > 3) && ((call->data[0] == 0x00 && call->data[1] == 0x00 && call->data[2] == 0x00 && call->data[3] == 0x01) ||
        (call->data[0] == 0xff && call->data[1] == 0xff && call->data[2] == 0xff && call->data[3] == 0xff))))
    {
        uint32_t i = 0;
        uint8_t InsertPrivData = !sps_pps_in_stream;
        uint32_t PacketLength = 0;
        uint32_t FakeStartCode = (call->Version << 8) | PES_VERSION_FAKE_START_CODE;
        iov[ic++].iov_base = PesHeader;
        
        while (InsertPrivData && i < 36 && (call->len - i) > 5)
        {
            if ( (call->data[i] == 0x00 && call->data[i+1] == 0x00 && call->data[i+2] == 0x00 && call->data[i+3] == 0x01 && (call->data[i+4] == 0x67 || call->data[i+4] == 0x68)) )
            {
                InsertPrivData = 0;
                sps_pps_in_stream = 1;
            }
            i += 1;
        }
        
        if (InsertPrivData && call->private_size > 0 /*&& initialHeader*/) // some rtsp streams can update codec data at runtime
        {
            initialHeader = 0;
            iov[ic].iov_base  = call->private_data;
            iov[ic++].iov_len = call->private_size;
            PacketLength     += call->private_size;
        }
        
        iov[ic].iov_base  = call->data;
        iov[ic++].iov_len = call->len;
        PacketLength     += call->len;

        iov[0].iov_len = InsertPesHeaderWithDts(PesHeader, -1, MPEG_VIDEO_PES_START_CODE, VideoPts, call->Dts, FakeStartCode);

        return call->WriteV(call->fd, iov, ic);
    }
    else if (!call->private_data || call->private_size < 7 || 1 != call->private_data[0])
    {
        h264_err("No valid private data available! [%d]\n", (int)call->private_size);
        return 0;
    }

    uint32_t PacketLength = 0;

    ic = 0;
    iov[ic++].iov_base = PesHeader;

    /* Bugfix: frueher lief dieser Block bei jedem Frame (avc3 bleibt fuer normale
     * Dateien immer 0), wodurch SPS/PPS auf JEDEM Frame neu an den Decoder ging.
     * h265.c schuetzt dieselbe Stelle korrekt mit initialHeader - hier fehlte das.
     * Ein wiederholt gesendetes SPS/PPS kann den Decoder zu einem Reset seiner
     * Referenzbild-Verwaltung (DPB) und der Crop-Parameter verleiten. */
    if (!avc3 && initialHeader)
    {
        if (CodecData)
        {
            free(CodecData);
            CodecData = NULL;
        }
        
        uint8_t  *private_data = call->private_data;
        uint32_t  private_size = call->private_size;
    
        if ( PreparCodecData(private_data, private_size, &NalLengthBytes))
        {
            UpdateExtraData(&private_data, &private_size, call->data, call->len);
            PreparCodecData(private_data, private_size, &NalLengthBytes);
        }
        
        if (private_data != call->private_data)
        {
            avc3 = 1;
            free(private_data);
            private_data = NULL;
        }
        
        if (CodecData != NULL)
        {
            iov[ic].iov_base  = CodecData;
            iov[ic++].iov_len = CodecDataLen;
            PacketLength     += CodecDataLen;
            initialHeader = 0;
        }
    }

    if (CodecData != NULL)
    {
        uint32_t pos = 0;
        do
        {
            if (ic >= IOVEC_SIZE)
            {
                h264_err(">> Drop data due to ic overflow\n");
                break;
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
            
            iov[ic].iov_base  = Head;
            iov[ic++].iov_len = sizeof(Head);
            PacketLength += sizeof(Head);
            
            iov[ic].iov_base  = call->data + pos;
            iov[ic++].iov_len = pack_len;
            PacketLength     += pack_len;
    
            pos += pack_len;
            
        } while ((pos + NalLengthBytes) < call->len);
        
        h264_printf (10, "<<<< PacketLength [%d]\n", PacketLength);
        iov[0].iov_len = InsertPesHeaderWithDts(PesHeader, -1, MPEG_VIDEO_PES_START_CODE, VideoPts, call->Dts, 0);
        
        len = call->WriteV(call->fd, iov, ic);
        PacketLength += iov[0].iov_len;
        if (PacketLength != len)
        {
            h264_err("<<<< not all data have been written [%d/%d]\n", len, PacketLength);
        }
    }

    h264_printf (10, "< len %d\n", len);
    return len;
}

static int writeReverseData(void* _call)
{
    WriterAVCallData_t* call = (WriterAVCallData_t*) _call;
    
    return 0;
}
/* ***************************** */
/* Writer  Definition            */
/* ***************************** */

static WriterCaps_t caps = {
    "h264",
    eVideo,
    "V_MPEG4/ISO/AVC",
    VIDEO_ENCODING_H264,
    STREAMTYPE_MPEG4_H264,
    CT_H264
};

struct Writer_s WriterVideoH264 = {
    &reset,
    &writeData,
    &writeReverseData,
    &caps
};
