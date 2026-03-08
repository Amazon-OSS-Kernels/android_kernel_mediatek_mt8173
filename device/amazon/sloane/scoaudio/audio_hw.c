/*
 * Copyright (C) 2012 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/***************************************************************************
 * File:
 *     $Workfile:audio_hw.c
 *
 * The following software/firmware have been modified by MediaTek Inc. 
 */
 /****************************************************************************/

#define LOG_TAG "audio_sco_hw"

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <sys/time.h>

#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <stdarg.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <poll.h>

#include <sys/ioctl.h>
#include <sys/mman.h>


#include <cutils/log.h>
#include <cutils/str_parms.h>
#include <cutils/properties.h>

#include <utils/Timers.h>

#include <hardware/hardware.h>
#include <system/audio.h>
#include <hardware/audio.h>
#include <audio_utils/resampler.h>
#include <audio_utils/echo_reference.h>

#include <bluetooth.h>
#include <sco.h>

#include "sbc_utils.h"
#include <sbc.h>
#include <sbc.h>
#include <sbcplc.h>

#define SRC_BDADDR (&(bdaddr_t) {{0x0,0x0c,0x43,0x37,0x01,0xe4}})
#define DST_BDADDR (&(bdaddr_t) {{0x0,0x24,0x1c,0xc3,0x0a,0xdb}})
#define BT_VOICE_TRANSPARENT			0x0003
#define BT_VOICE_CVSD_16BIT			0x0060
#define BT_VOICE_WBS				0x0200
#define BT_VOICE_CVSD_16BIT_16k		0x2000

#define STEREO_PCM_FRAME_SIZE 4
#define SCO_FRAME_SIZE 2
#define SCO_PACKET_SIZE 24     
#define PCM_PACKET_SIZE 256 
#define SCO_PACKET_SIZE_16k 99
#define SCO_PACKET_SIZE_WBS 24
#define MAX_SCO_PACKETS 10
#define SCO_OUT_BUFFER_SIZE (msco_packet_size * MAX_SCO_PACKETS)
#define MSBC_IN_BUFFER_SIZE  (msco_packet_size * MAX_SCO_PACKETS)
#define PCM_BUFFER_SIZE  (pcm_packet_size * MAX_SCO_PACKETS)
#define SCO_SAMPLING_RATE_8K	8000
#define SCO_SAMPLING_RATE_16K	16000
#define STEREO_CHN_COUNT 2
#define DEFAULT_OUT_SAMPLING_RATE 48000
#define DELAY_FOR_ISOC_CHANNEL 0


/* An mSBC frame shall have the synchronization header H2 before every frame,
which contains 12 bit synchronization word and a 2 bit sequence number.
1000 0000 0001 SN0(2 bits) SN1(2bits)
*/
const char esco_h2_sync_word[2] = {0x01, 0x08};      // data in the air:
#define MSBC_SYNC_WORD          0xad
#define MSBC_FRAME_SIZE         60

/* For DEBUG pupose */
#undef DEBUG_PRINT_SCO_PACKET

int sk_global = -1;

int msco_sampling_rate = SCO_SAMPLING_RATE_8K;
int msco_packet_size = SCO_PACKET_SIZE;
int pcm_packet_size = PCM_PACKET_SIZE;

typedef enum {
    CONNECTED,
    DISCONNECTED,
} sco_state;

static bdaddr_t bdaddr;

struct sco_common {
    int socket;
    sco_state curr_state;
};

struct sco_audio_device {
    struct audio_hw_device hw_device;
    struct sco_common sco_cm;
    pthread_mutex_t lock; /* see note below on mutex acquisition order */
    bool standby;
};

struct sco_stream_out {
    struct audio_stream_out stream;
    struct sco_common sco_cm;
    struct sco_audio_device *dev;

    // sco resampler

    struct resampler_itfe *resampler_sco;
    struct resampler_itfe *resampler_sco_16k;
    pthread_mutex_t lock; /* see note below on mutex acquisition order */
    bool standby;
    char *sco_out_stereo_buffer;
    char *sco_out_mono_buffer;
};

struct sco_stream_in {
    struct audio_stream_in stream;
    struct sco_common sco_cm;
    struct sco_audio_device *dev;
    pthread_mutex_t lock;
    bool standby;
    uint32_t requested_rate;
    uint32_t main_channels;
};

static inline void bdcpy(bdaddr_t *dst, const bdaddr_t *src)
{
	memcpy(dst, src, sizeof(bdaddr_t));
}

/* Socket connection/read/write APIs */
static int do_connect()
{
    struct sockaddr_sco addr;
    struct sco_conninfo conn;
    socklen_t optlen;
    struct bt_voice opts;
    int sk;

    struct timeval timeout;
    timeout.tv_sec = 0;
    timeout.tv_usec = 30000; // 30 ms

    ALOGD("do_connect");

    bdcpy(&bdaddr, SRC_BDADDR);
    /* Create socket */
    sk = socket(PF_BLUETOOTH, SOCK_SEQPACKET, BTPROTO_SCO);
    if (sk < 0) {
        ALOGE("Can't create socket: Error - %s (%d)", strerror(errno), errno);
        return -1;
    }
    /* Bind to local address */
    memset(&addr, 0, sizeof(addr));
    addr.sco_family = AF_BLUETOOTH;
    bdcpy(&addr.sco_bdaddr, &bdaddr);

    if (bind(sk, (struct sockaddr *) &addr, sizeof(addr)) < 0) {
        ALOGE("Can't bind socket: Error - %s (%d)", strerror(errno), errno);
        goto error;
    }

    /* Connect to remote device */

    memset(&addr, 0, sizeof(addr));
    addr.sco_family = AF_BLUETOOTH;
    bdcpy(&addr.sco_bdaddr, DST_BDADDR);

    if(msco_sampling_rate == SCO_SAMPLING_RATE_16K)
    {
        /* check if wbs codec is chosen. */
        if(msco_packet_size == SCO_PACKET_SIZE_WBS)
        {
            opts.setting = BT_VOICE_WBS;
            ALOGD("BT VOICE WBS is chosen");
        }
        else
        {
            opts.setting = BT_VOICE_CVSD_16BIT_16k;
            msco_packet_size = SCO_PACKET_SIZE_16k;
            ALOGD("BT VOICE 16k channel chosen");
        }
    }
    else
    {
        opts.setting = BT_VOICE_CVSD_16BIT;
        msco_packet_size = SCO_PACKET_SIZE;
        ALOGD("BT VOICE 8k channel chosen");
    }

    if (setsockopt(sk, SOL_BLUETOOTH, BT_VOICE, &opts, sizeof(opts)) < 0)
    {
        ALOGE("Can't set socket options:%s (%d)",strerror(errno), errno);
        goto error;
    }

    if (setsockopt(sk,SOL_SOCKET,SO_RCVTIMEO,(char *)&timeout,sizeof(struct timeval)) < 0)
        ALOGE("set timeout fail");
    else
        ALOGD("set timeout pass");

    if (connect(sk, (struct sockaddr *) &addr, sizeof(addr)) < 0) {
        ALOGE("Can't connect: Error %s (%d)",strerror(errno), errno);
        goto error;
    }

    sk_global = sk;
    ALOGD("Socket sk_global = %d", sk_global);
    return 0;

error:
    close(sk);
    return -1;
}

#ifdef DEBUG_PRINT_SCO_PACKET
/*
 * Debug function to print a buffer in hexadecimal form with adding ASCII
 * codes at the end.
 */
static void dump_buffer(const unsigned char* buf, unsigned n) {
    /* Number of ASCII characters following HEX data */
    #define DUMP_BUFFER_CHAR_LEN    16

    /* Length of the buffer for HEX data:
          3 - two charcaters for single HEX plus one space */
    #define DUMP_BUFFER_HEX_LEN     (DUMP_BUFFER_CHAR_LEN * 3)

    /* Size of the buffer/string to hold full line (HEX + ASCII):
         2 - space between HEX and ASCII data in the string;
         1 - placeholder for null terminated character */
    #define DUMP_BUFFER_LINE_LEN    (DUMP_BUFFER_HEX_LEN + 2 + \
                                     DUMP_BUFFER_CHAR_LEN + 1)

    if (buf != NULL && n > 0){
        char str[DUMP_BUFFER_LINE_LEN] = { 0 };
        unsigned int i = 0;
        unsigned int pos_hex = 0;
        unsigned int pos_char = 0;

        memset(str, ' ', DUMP_BUFFER_LINE_LEN);

        for (i = 0; i < n; i++){
            pos_hex += sprintf(str + pos_hex, "%02X ", buf[i]);
            pos_char += sprintf(str + DUMP_BUFFER_HEX_LEN + 1 + pos_char,
                                "%c",
                                isprint(buf[i]) ? buf[i] : '.');

            if (((i+1) % DUMP_BUFFER_CHAR_LEN) == 0 || (i+1) == n) {
                str[pos_hex] = ' ';
                ALOGD("[sco]%s\n", str);
                memset(str, ' ', DUMP_BUFFER_LINE_LEN);
                pos_hex = pos_char = 0;
            }
        }
    }
}
#endif /* DEBUG_PRINT_SCO_PACKET */

char msbc_fragment_data[MSBC_FRAME_SIZE];
int msbc_fragment_data_size;

static char* recompose_buffer(char* buf, int size, int *out_size)
{
    int i = 0;
    int count_frame = 0;
    char *buf_recomp;
    char sync_head[3] = {0};
    char *p_buf = buf;
    
    ALOGD("recompose_buffer(): msbc fragment data size: %d, buf size:%d", msbc_fragment_data_size, size);
    
    buf_recomp = malloc(size + msbc_fragment_data_size);  //TODO: need to find out when to free the buffer
    if (buf_recomp == NULL)
    {
        ALOGE("recompose_buffer(): Couldn't allocate recompose buffer.");
        return NULL;
    }

    memset(buf_recomp, 0, size + msbc_fragment_data_size);

    // check if there is any fragment data first, and copy to recomosed buffer
    if (msbc_fragment_data_size > 0)
    {
        memcpy(buf_recomp, msbc_fragment_data, msbc_fragment_data_size);
    }

	// combine the data with last fragment data
	if(msbc_fragment_data_size != 0 && size >= (MSBC_FRAME_SIZE-msbc_fragment_data_size))
	{
		ALOGD("recompose_buffer(): combine the data with last fragment data");
		int remained_data_size = MSBC_FRAME_SIZE-msbc_fragment_data_size;
		memcpy(buf_recomp + msbc_fragment_data_size, p_buf, remained_data_size);
		count_frame++;
		p_buf = p_buf + remained_data_size;
		i = i + remained_data_size;

		// reset fragment buffer
		memset(msbc_fragment_data, 0, sizeof(msbc_fragment_data));
		msbc_fragment_data_size = 0;
	}

    for (; i < size; i++)
    {
        // find H2 sync header
        strncpy(sync_head, p_buf, 3);
        sync_head[0] = sync_head[0] & 0xff;
        sync_head[1] = sync_head[1] & 0x0f;
        
        if ((strncmp(sync_head, esco_h2_sync_word, 2) == 0) 
            && (sync_head[2] == MSBC_SYNC_WORD))
        {
            ALOGD("recompose_buffer(): h2 sync header is found, count_frame: %d", count_frame);

            if (size - i >= MSBC_FRAME_SIZE)
            {
                memcpy(buf_recomp + count_frame*MSBC_FRAME_SIZE, p_buf, MSBC_FRAME_SIZE);  
                p_buf += (MSBC_FRAME_SIZE - 1); // p_buf++ outside the loop
                i += (MSBC_FRAME_SIZE - 1); // i++ outside the loop
                count_frame++;
            }
            else
            {
                ALOGD("recompose_buffer(): not enough data, left data size: %d", size-i);
                memset(msbc_fragment_data, 0, sizeof(msbc_fragment_data));
                msbc_fragment_data_size = size - i;
                memcpy(msbc_fragment_data, p_buf, msbc_fragment_data_size);
                break;
            }
        }
        p_buf++; // move to next byte to get the sync head
    }

    *out_size = count_frame*MSBC_FRAME_SIZE;

    return buf_recomp;
}

/* We will receive mSBC data from Bluetooth Driver, we need to decode
 * the data and then return it to AudioFlinger                        */

static int recv_sco_packets(char *buf, int size, int sk_read)
{
    int total=0,loop_count = MAX_SCO_PACKETS, bytes_recvd = 0;
    char *recomp_buf = NULL , *msbc_buf = NULL;
    int msbc_len;
    int msbc_frame_len = 0, pcm_len = 0, len = 0;

    if(sk_read < 0)
    {
      ALOGE(" recv_sco_packet() : Socket is not opened. ");
      return 0;
    }

    if(buf == NULL)
    {
       ALOGE(" recv_sco_packet() : Buffer Allocated is NULL!!!");
       return 0;
    }

    msbc_buf = malloc(MSBC_IN_BUFFER_SIZE);
    if (msbc_buf == NULL)
    {
        ALOGE("recv_sco_packets(): Couldn't allocate msbc buffer.");
        return NULL;
    }

	// total < 240 && loop_count (10) > 0
    while ((total < MSBC_IN_BUFFER_SIZE) && (loop_count--))
    {
        bytes_recvd = recv(sk_read, msbc_buf+total, msco_packet_size, 0);
        ALOGD(" recv_sco_packet() : bytes_recvd : %d ",bytes_recvd);

        if (bytes_recvd <= 0)
        {
            bytes_recvd = 0;
            ALOGE(" recv_sco_packet() : ERROR on recv() call. !!!");
            continue;
        }
        total = total + bytes_recvd;
    }

#ifdef DEBUG_PRINT_SCO_PACKET
    dump_buffer(msbc_buf,total);
#endif
    /* Recompose the data so the buffer contains well formed mSBC frames */
    recomp_buf = recompose_buffer(msbc_buf, total, &msbc_len);
    
    if(recomp_buf == NULL)
    {
    	ALOGE("recv_sco_packets():recomp_buf is null");
        return 0;
    }

#ifdef DEBUG_PRINT_SCO_PACKET
    dump_buffer(recomp_buf,msbc_len);
#endif

    while(msbc_len > 0)
    {
        /* Convert mSBC frames into PCM */
        if (handle_msbc_data(recomp_buf + msbc_frame_len , MSBC_FRAME_SIZE , buf + pcm_len, &len ) != 0)
        {
            ALOGE("handle_msbc_data returned ERROR ");
            if (recomp_buf != NULL)
            {
                free(recomp_buf);
            }
            if( msbc_buf != NULL)
            {
                free(msbc_buf);
            }
            return 0;
        }
        msbc_frame_len += MSBC_FRAME_SIZE;
        msbc_len -= MSBC_FRAME_SIZE ;
        pcm_len += len;
    }
    ALOGD(" recv_sco_packet() :  msbc_frame_len : %d , msbc_len : %d , pcm_len : %d",msbc_frame_len,msbc_len,pcm_len);
    
    /* mSBC data received over the air is in BE, convert it to LE */
    be_to_le(buf,pcm_len);
#ifdef DEBUG_PRINT_SCO_PACKET
    dump_buffer(buf,pcm_len);
#endif
    // free recomp_buf after decode

    if (recomp_buf != NULL)
    {
        free(recomp_buf);
    }
    if( msbc_buf != NULL)
    {
        free(msbc_buf);
    }
    return pcm_len;
}

int send_sco_packet( char *sendbuf, int tx_buffer_size, int sk_write)
{
    int total_bytes = 0;

    if (sk_write < 0)
    {
        ALOGE("send_sco_packet() :  socket is not created. Returning !!!!!");
        return -1;
    }

    while (tx_buffer_size > total_bytes) {
        if((tx_buffer_size - total_bytes) < msco_packet_size)
        {
            ALOGD("Send mode break : condition (tx_buffer_size - total_bytes) < so.mtu");
            break;
        }
        if (send(sk_write, sendbuf + total_bytes, msco_packet_size, 0) <= 0) {
            ALOGE("Send mode  : Send failed: %s (%d)",strerror(errno), errno);
            break;
        }
        total_bytes += msco_packet_size;
    }
	return total_bytes;
}


static int do_disconnect()
{
	ALOGD("do_disconnect");

    if (shutdown(sk_global,1) < 0) {
        ALOGE("Can't disconnect: Error %s (%d)",strerror(errno), errno);
        return -1;
    }

    sk_global = -1;
    return 0;
}
/* API functions */

static uint32_t out_get_sample_rate(const struct audio_stream *stream)
{
    return DEFAULT_OUT_SAMPLING_RATE;
}

static int out_set_sample_rate(struct audio_stream *stream, uint32_t rate)
{
    return 0;
}

static size_t out_get_buffer_size(const struct audio_stream *stream)
{
    struct sco_stream_out *out = (struct sco_stream_out *)stream;
    return SCO_OUT_BUFFER_SIZE * (out_get_sample_rate(&out->stream.common)/msco_sampling_rate) * (STEREO_PCM_FRAME_SIZE/SCO_FRAME_SIZE);
}

static uint32_t out_get_channels(const struct audio_stream *stream)
{
    return AUDIO_CHANNEL_OUT_STEREO;
}

static audio_format_t out_get_format(const struct audio_stream *stream)
{
    return AUDIO_FORMAT_PCM_16_BIT;
}

static int out_set_format(struct audio_stream *stream, audio_format_t format)
{
    return 0;
}

static int out_standby(struct audio_stream *stream)
{
    struct sco_stream_out *out = (struct stream_out *)stream;

    return -ENOSYS;
}

static int out_dump(const struct audio_stream *stream, int fd)
{
    return -ENOSYS;
}

static int out_set_parameters(struct audio_stream *stream, const char *kvpairs)
{
    struct sco_stream_out *out = (struct sco_stream_out *)stream;
    struct sco_audio_device *sco_dev = out->dev;
    struct str_parms *parms;
    char value[32];
    int ret;

    /* TODO - set parameters on sco headset */

    return 0;
}

static char * out_get_parameters(const struct audio_stream *stream, const char *keys)
{
    return strdup("");
}

static uint32_t out_get_latency(const struct audio_stream_out *stream)
{
    return 0;
}

static int out_set_volume(struct audio_stream_out *stream, float left,
                          float right)
{
    return -ENOSYS;
}

static ssize_t out_write(struct audio_stream_out *stream, const void* buffer,
                         size_t bytes)
{
    struct sco_stream_out *out = (struct sco_stream_out *)stream;
    static nsecs_t currentTime = 0, previousTime = 0;
    int ret;

    int in_frames = out_get_buffer_size(&out->stream.common)/STEREO_PCM_FRAME_SIZE; 
    int out_frames = (in_frames * msco_sampling_rate)/out_get_sample_rate(&out->stream.common);

    if (!out->sco_out_stereo_buffer){
        out->sco_out_stereo_buffer = malloc(SCO_OUT_BUFFER_SIZE*2);
        if (!out->sco_out_stereo_buffer) {
            ALOGE(" Couldn't allocate the stereo resampling buffer ");
            goto err;
        }
    }

    if(msco_packet_size == SCO_PACKET_SIZE){
        ret = out->resampler_sco->resample_from_input(out->resampler_sco,
                                         (int16_t *)buffer,
                                         &in_frames,
                                         (int16_t *)out->sco_out_stereo_buffer,
                                         &out_frames);
    }
    else{
        ret = out->resampler_sco_16k->resample_from_input(out->resampler_sco_16k,
                                         (int16_t *)buffer,
                                         &in_frames,
                                         (int16_t *)out->sco_out_stereo_buffer,
                                         &out_frames);
    }

    if (ret != 0) {
        goto err;
    }

    if (!out->sco_out_mono_buffer) {
        out->sco_out_mono_buffer = malloc(SCO_OUT_BUFFER_SIZE);
        if (!out->sco_out_mono_buffer) {
            ALOGE(" Couldn't allocate the downmixing buffer ");
            goto err;
        }
    }

    downmix_to_mono_i16_from_stereo_i16(out->sco_out_mono_buffer, out->sco_out_stereo_buffer, out_frames);

    if (sk_global > 0) {
        ret = send_sco_packet(out->sco_out_mono_buffer, out_frames * SCO_FRAME_SIZE, sk_global);		
        if (!ret) {
            ALOGE(" send_sco_packet --- failed");
            goto err;
        }
    }
    else
    {
        goto err;
    }

    usleep((out_frames * 1000000l)/msco_sampling_rate);
    return bytes;

err:
    usleep((out_frames * 1000000l)/msco_sampling_rate);
    return 0;
}

static int out_get_render_position(const struct audio_stream_out *stream,
                                   uint32_t *dsp_frames)
{
    return -EINVAL;
}

static int out_add_audio_effect(const struct audio_stream *stream, effect_handle_t effect)
{
    return -ENOSYS;
}

static int out_remove_audio_effect(const struct audio_stream *stream, effect_handle_t effect)
{
    return -ENOSYS;
}

static int out_get_next_write_timestamp(const struct audio_stream_out *stream,
                                        int64_t *timestamp)
{
    return -EINVAL;
}

static int sco_dev_open_output_stream(struct audio_hw_device *dev,
                                   audio_io_handle_t handle,
                                   audio_devices_t devices,
                                   audio_output_flags_t flags,
                                   struct audio_config *config,
                                   struct audio_stream_out **stream_out)
{
    struct sco_audio_device *sco_dev = (struct sco_audio_device *)dev;
    struct sco_stream_out *out;
    int ret;

    ALOGD("sco_dev_open_output_stream");

    out = (struct sco_stream_out *)calloc(1, sizeof(struct sco_stream_out));
    if (!out)
        return -ENOMEM;

    out->stream.common.get_sample_rate = out_get_sample_rate;
    out->stream.common.set_sample_rate = out_set_sample_rate;
    out->stream.common.get_buffer_size = out_get_buffer_size;
    out->stream.common.get_channels = out_get_channels;
    out->stream.common.get_format = out_get_format;
    out->stream.common.set_format = out_set_format;
    out->stream.common.standby = out_standby;
    out->stream.common.dump = out_dump;
    out->stream.common.set_parameters = out_set_parameters;
    out->stream.common.get_parameters = out_get_parameters;
    out->stream.common.add_audio_effect = out_add_audio_effect;
    out->stream.common.remove_audio_effect = out_remove_audio_effect;
    out->stream.get_latency = out_get_latency;
    out->stream.set_volume = out_set_volume;
    out->stream.write = out_write;
    out->stream.get_render_position = out_get_render_position;
    out->stream.get_next_write_timestamp = out_get_next_write_timestamp;

    out->dev = sco_dev;

    //config->format = out_get_format(&out->stream.common);
    //config->channel_mask = out_get_channels(&out->stream.common);
    //config->sample_rate = out_get_sample_rate(&out->stream.common);

    out->standby = true;

    /* initalize the resampler and buffers */

    ret = create_resampler(out_get_sample_rate(&out->stream.common),
                           SCO_SAMPLING_RATE_8K,
                           2,
                           RESAMPLER_QUALITY_DEFAULT,
                           NULL,
                           &(out->resampler_sco));
    if (ret != 0) {
        ALOGE(" Create resampler 8k returning error");
        goto err_open;
    }

    ret = create_resampler(out_get_sample_rate(&out->stream.common),
                           SCO_SAMPLING_RATE_16K,
                           2,
                           RESAMPLER_QUALITY_DEFAULT,
                           NULL,
                           &(out->resampler_sco_16k));
    if (ret != 0) {
        ALOGE(" Create resampler for 16k returning error");
        goto err_open;
    }

    *stream_out = &out->stream;
    return 0;

err_open:
    free(out);
    *stream_out = NULL;
    return ret;
}


static void sco_dev_close_output_stream(struct audio_hw_device *dev,
                                     struct audio_stream_out *stream)
{
    struct sco_stream_out *out = (struct sco_stream_out *)stream;

    ALOGD("sco_dev_close_output_stream");

    //out_standby(&stream->common);
    if (out->sco_out_stereo_buffer)
        free(out->sco_out_stereo_buffer);

    if (out->sco_out_mono_buffer)
        free(out->sco_out_mono_buffer);

    if (out->resampler_sco)
        release_resampler(out->resampler_sco);

    if (out->resampler_sco_16k)
        release_resampler(out->resampler_sco_16k);

    free(stream);
}

static int sco_dev_set_parameters(struct audio_hw_device *dev, const char *kvpairs)
{
    ALOGD("sco_dev_set_parameters %s",kvpairs);
    if(!strcmp(kvpairs,"bt_wbs=on"))
    {
        msco_packet_size = SCO_PACKET_SIZE_WBS;
    }
    return 0;
}

static char * sco_dev_get_parameters(const struct audio_hw_device *dev,
                                  const char *keys)
{
    return strdup("");
}

static int sco_dev_init_check(const struct audio_hw_device *dev)
{
    return 0;
}

static int sco_dev_set_voice_volume(struct audio_hw_device *dev, float volume)
{
    return -ENOSYS;
}

static int sco_dev_set_master_volume(struct audio_hw_device *dev, float volume)
{
    return -ENOSYS;
}

static int sco_dev_set_mode(struct audio_hw_device *dev, audio_mode_t mode)
{
    return 0;
}

static int sco_dev_set_mic_mute(struct audio_hw_device *dev, bool state)
{
    return -ENOSYS;
}

static int sco_dev_get_mic_mute(const struct audio_hw_device *dev, bool *state)
{
    return -ENOSYS;
}

static size_t sco_dev_get_input_buffer_size(const struct audio_hw_device *dev,
                                         const struct audio_config *config)
{
    /* Since We are deecoding mSBC into PCM, send PCM buffer size */
    return PCM_BUFFER_SIZE;
}
/* API functions */

static uint32_t in_get_sample_rate(const struct audio_stream *stream)
{
    struct sco_stream_in *in = (struct sco_stream_in *)stream;
    ALOGD("in_get_sample_rate - %d",in->requested_rate);
    return in->requested_rate;
}

static int in_set_sample_rate(struct audio_stream *stream, uint32_t rate)
{
    return 0;
}

static size_t in_get_buffer_size(const struct audio_stream *stream)
{
    return PCM_BUFFER_SIZE;
}

static uint32_t in_get_channels(const struct audio_stream *stream)
{
    struct sco_stream_in *in = (struct sco_stream_in *)stream;
    return in->main_channels;
}

static audio_format_t in_get_format(const struct audio_stream *stream)
{
    return AUDIO_FORMAT_PCM_16_BIT;
}

static int in_set_format(struct audio_stream *stream, audio_format_t format)
{
    return 0;
}

static int in_standby(struct audio_stream *stream)
{
    struct sco_stream_in *in = (struct sco_stream_in *)stream;

    return -ENOSYS;
}

static int in_dump(const struct audio_stream *stream, int fd)
{
    return 0;
}

static int in_add_audio_effect(const struct audio_stream *stream,
                                                     effect_handle_t effect)
{
    return -ENOSYS;
}

static int in_remove_audio_effect(const struct audio_stream *stream,
                                                     effect_handle_t effect)
{
    return -ENOSYS;
}

static int in_set_parameters(struct audio_stream *stream, const char *kvpairs)
{
    struct sco_stream_in *in = (struct sco_stream_in *)stream;
    struct sco_audio_device *sco_dev = in->dev;
    struct str_parms *parms;
    char value[32];
    int ret;
    int routing = 0;

    // TODO -
    //parms = str_parms_create_str(kvpairs);
    //str_parms_destroy(parms);

    return 0;
}

static char * in_get_parameters(const struct audio_stream *stream, const char *keys)
{
    return strdup("");
}

static uint32_t in_get_latency(const struct audio_stream_in *stream)
{
    return 0;
}

static int in_set_volume(struct audio_stream_in *stream, float left,
                          float right)
{
    return -ENOSYS;
}

/** set the input gain for the audio driver. This method is for future use */
static int in_set_gain(struct audio_stream_in *stream, float gain) {
    return -ENOSYS;
}

/** Read audio buffer in from audio driver. Returns number of bytes read, or a
 *  negative status_t. If at least one frame was read prior to the error,
 *  read should return that byte count and then return an error in the
 *  subsequent call.
 */

ssize_t in_read(struct audio_stream_in *stream, void* buffer,
                size_t bytes) {

    int total_bytes_read = 0;
    struct sco_stream_in *in = (struct sco_stream_in *)stream;
    static int delay_count = 0;

    /* Will keep this delay on enabling ISOC channel for now. Doing it after 10 tries.*/
#if DELAY_FOR_ISOC_CHANNEL
    if(delay_count < 10)
    {
        usleep(100);
        delay_count++;
        return 0;
    }
#endif

    if ((sk_global < 0) && ((in->requested_rate == SCO_SAMPLING_RATE_8K) || (in->requested_rate == SCO_SAMPLING_RATE_16K)))
    {
        msco_sampling_rate = in->requested_rate;
        if (do_connect()) {
            ALOGE(" do_connect returned error, go to err_return");
            goto err_return;
        }
    }
    total_bytes_read = recv_sco_packets(buffer, PCM_BUFFER_SIZE, sk_global);
    ALOGD(" total_bytes_read : %d ",total_bytes_read);
    return total_bytes_read;

err_return:
    return 0;
}


uint32_t in_get_input_frames_lost(struct audio_stream_in *stream) {
    return 0;
}

/* Creates an audio patch between several source and sink ports.
 * The handle is allocated by the HAL and should be unique for this
 * audio HAL module. */
int create_audio_patch(struct audio_hw_device *dev,
                               unsigned int num_sources,
                               const struct audio_port_config *sources,
                               unsigned int num_sinks,
                               const struct audio_port_config *sinks,
                               audio_patch_handle_t *handle)
{
    return -ENOSYS;
}

/* Release an audio patch */
int release_audio_patch(struct audio_hw_device *dev,
                               audio_patch_handle_t handle)
{
    return -ENOSYS;
}

static int sco_dev_open_input_stream(struct audio_hw_device *dev,
                                  audio_io_handle_t handle,
                                  audio_devices_t devices,
                                  struct audio_config *config,
                                  struct audio_stream_in **stream_in)
{
    struct sco_audio_device *sco_dev = (struct sco_audio_device *)dev;
    struct sco_stream_in *in;
    int ret;

    ALOGD("sco_dev_open_input_stream");

    in = (struct sco_stream_in *)calloc(1, sizeof(struct sco_stream_in));
    if (!in)
        return -ENOMEM;

    in->stream.common.get_sample_rate = in_get_sample_rate;
    in->stream.common.set_sample_rate = in_set_sample_rate;
    in->stream.common.get_buffer_size = in_get_buffer_size;
    in->stream.common.get_channels = in_get_channels;
    in->stream.common.get_format = in_get_format;
    in->stream.common.set_format = in_set_format;
    in->stream.common.standby = in_standby;
    in->stream.common.dump = in_dump;
    in->stream.common.set_parameters = in_set_parameters;
    in->stream.common.get_parameters = in_get_parameters;
    in->stream.common.add_audio_effect = in_add_audio_effect;
    in->stream.common.remove_audio_effect = in_remove_audio_effect;
    in->stream.read = in_read;
    in->stream.set_gain = in_set_gain;
    in->stream.get_input_frames_lost = in_get_input_frames_lost;

    in->dev = sco_dev;

    in->standby = true;
    in->requested_rate = config->sample_rate;

    in->main_channels = config->channel_mask;

    *stream_in = &in->stream;
    return 0;

}

static void sco_dev_close_input_stream(struct audio_hw_device *dev,
                                   struct audio_stream_in *stream)
{
    /* clear the buffers and socket params */
    ALOGD("sco_dev_close_input_stream");
    struct sco_stream_in *in = (struct sco_stream_in *)stream;
	int ret = 0;

	if (sk_global > 0) {
		ret = do_disconnect();

		if(ret < 0)
            ALOGE("sco_dev_close_input_stream: disconnect fail");
	}

    free(stream);
	ALOGD("sco_dev_close_input_stream done");
}

static int sco_dev_dump(const audio_hw_device_t *device, int fd)
{
    return 0;
}

static int sco_dev_close(hw_device_t *device)
{
    struct sco_audio_device *sco_dev = (struct sco_audio_device *)device;

    free(device);
    return 0;
}

static int sco_dev_open(const hw_module_t* module, const char* name,
                     hw_device_t** device)
{
    struct sco_audio_device *sco_dev;
    int ret;
    if (strcmp(name, AUDIO_HARDWARE_INTERFACE) != 0)
        return -EINVAL;

    sco_dev = calloc(1, sizeof(struct sco_audio_device));
    if (!sco_dev)
        return -ENOMEM;

    ALOGD("sco_dev_open() ");
    sco_dev->hw_device.common.tag = HARDWARE_DEVICE_TAG;
    sco_dev->hw_device.common.version = AUDIO_DEVICE_API_VERSION_2_0;
    sco_dev->hw_device.common.module = (struct hw_module_t *) module;
    sco_dev->hw_device.common.close = sco_dev_close;

    sco_dev->hw_device.init_check = sco_dev_init_check;
    sco_dev->hw_device.set_voice_volume = sco_dev_set_voice_volume;
    sco_dev->hw_device.set_master_volume = sco_dev_set_master_volume;
    sco_dev->hw_device.set_mode = sco_dev_set_mode;
    sco_dev->hw_device.set_mic_mute = sco_dev_set_mic_mute;
    sco_dev->hw_device.get_mic_mute = sco_dev_get_mic_mute;
    sco_dev->hw_device.set_parameters = sco_dev_set_parameters;
    sco_dev->hw_device.get_parameters = sco_dev_get_parameters;
    sco_dev->hw_device.get_input_buffer_size = sco_dev_get_input_buffer_size;
    sco_dev->hw_device.open_output_stream = sco_dev_open_output_stream;
    sco_dev->hw_device.close_output_stream = sco_dev_close_output_stream;
    sco_dev->hw_device.open_input_stream = sco_dev_open_input_stream;
    sco_dev->hw_device.close_input_stream = sco_dev_close_input_stream;
    sco_dev->hw_device.dump = sco_dev_dump;
    sco_dev->hw_device.create_audio_patch = create_audio_patch;
    sco_dev->hw_device.release_audio_patch = release_audio_patch;

    *device = &sco_dev->hw_device.common;

 /* Initialize SBC decoder */
    init_sbc_decoder();
    return 0;
}

static struct hw_module_methods_t hal_module_methods = {
    .open = sco_dev_open,
};

struct audio_module HAL_MODULE_INFO_SYM = {
    .common = {
        .tag = HARDWARE_MODULE_TAG,
        .module_api_version = AUDIO_MODULE_API_VERSION_0_1,
        .hal_api_version = HARDWARE_HAL_API_VERSION,
        .id = AUDIO_HARDWARE_MODULE_ID,
        .name = "SCO_HCI Audio HAL",
        .author = "The Android Open Source Project",
        .methods = &hal_module_methods,
    },
};
