/*
 * Copyright (C) 2014 Amazon.com Inc. or its affiliates.  All rights reserved.
 *
 */

#include <stdio.h>
#include <ctype.h>
#include <sys/poll.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/system_properties.h>
#include <fcntl.h>
#include <sbc.h>
#include <android/log.h>
#include "sbcplc.h"
#include "sbc_utils.h"
#include <cutils/sockets.h>
#include <cutils/log.h>


#define LOG_TAG "sbc_utils"
/* Globals */
static sbc_t sbc;

/* There are configurable android properties defined for this daemon:
 *     name of property     default value
 *     ----------------     -------------
 * [btremoted.decode.enabled]: [1]
 *     - When set to true, it decodes the msbc data
 *
 * [btremoted.plc.enabled]:    [1]
 *     - When set to true, it performs packet loss concealment.
 *
 * [btremoted.trim_length]:    [40]
 *     - This trimming was added to compensate for the transition from digital
 *       silence (what is outputted by Audience before it is active) to the
 *       first non-zero sample outputted by Audience. This caused an audible
 *       click which confused the ASR.  Default is set at 40ms.
 *     - At 40ms, this translates to 1280 bytes. btremoted waits
 *       until it receives more than 1280 bytes before sending the first
 *       packet stream data to the search agent.
 */
static int decode_enabled = 1;
static int plc_enabled = 0;
static int ntrim = 0;

static struct PLC_State plc_state;
static int last_seq_num = 0;

/* ZIR indices */
static short plc_in[FS] = { 0 };
static short plc_out[FS] = { 0 };
static unsigned char indices0[] =
    { 0xad, 0x00, 0x00, 0xc5, 0x00, 0x00, 0x00, 0x00, 0x77, 0x6d,
      0xb6, 0xdd, 0xdb, 0x6d, 0xb7, 0x76, 0xdb, 0x6d, 0xdd, 0xb6,
      0xdb, 0x77, 0x6d, 0xb6, 0xdd, 0xdb, 0x6d, 0xb7, 0x76, 0xdb,
      0x6d, 0xdd, 0xb6, 0xdb, 0x77, 0x6d, 0xb6, 0xdd, 0xdb, 0x6d,
      0xb7, 0x76, 0xdb, 0x6d, 0xdd, 0xb6, 0xdb, 0x77, 0x6d, 0xb6,
      0xdd, 0xdb, 0x6d, 0xb7, 0x76, 0xdb, 0x6c, 0x0 };

/* SCO packet sequence codes */
#define NUM_SEQ_CODES 4
static unsigned char SEQ_CODE_0 = 0x0;
static unsigned char SEQ_CODE_1 = 0x3;
static unsigned char SEQ_CODE_2 = 0xc;
static unsigned char SEQ_CODE_3 = 0xf;

typedef enum {
        STATUS_SUCCESS          =  0,
        STATUS_CLIENT_FAILED    = -1,
        STATUS_SCO_CLOSED       = -2,
        STATUS_SCO_FAILED       = -3,
        STATUS_SCO_NO_DATA      = -4,
        STATUS_SCO_DATA_FAILED  = -5

} STATUS;


void init_sbc_decoder()
{
    /* Initialize SBC decoder */
    sbc_init(&sbc, 0L);
    sbc.endian = SBC_BE;
}

void be_to_le(unsigned char *buf, int len) {
    int i;
    unsigned char tmp;
    for( i=0 ; i < len ; i+=2)
    {
        tmp = buf[i];
        buf[i] = buf[i+1];
        buf[i+1] = tmp;
    }
}

static int seq_code_to_num(int code) {
    if (code == SEQ_CODE_0)
        return 0;
    else if (code == SEQ_CODE_1)
        return 1;
    else if (code == SEQ_CODE_2)
        return 2;
    else if (code == SEQ_CODE_3)
        return 3;
    else
        return -1;
}


/*
 * Handler for mSBC data from SCO socket. The function decodes mSBC to PCM if decoder is enabled,
 * applies PLC (if enabled) and writes decoded data to main buffer.
 * Returns:
 *      STATUS_SUCCESS - data was handled successfully
 *      STATUS_SCO_DATA_FAILED - data handling failed
 */
int handle_msbc_data(unsigned char *msbc_frame, unsigned int in_data_len, unsigned char *pcm_buf, unsigned int * out_data_len ) {
    int ret = STATUS_SUCCESS;
    unsigned char *msbc_data = NULL;
    uint32_t msbc_data_len   = 0;
 
    msbc_data = msbc_frame + MSBC_SYNC_OFFSET;
    msbc_data_len = in_data_len - MSBC_SYNC_OFFSET;

    /* Only handle frames containing mSBC audio */
    if (msbc_data == NULL || msbc_data_len <= 0 || msbc_data[0] != MSBC_SYNC_CODE) {
        ALOGE("Skip non mSBC frame!\n");

	// for testing script 
	if (msbc_data[0] != MSBC_SYNC_CODE) {
	    ALOGE("Bad frame received: doesn't contain MSBC audio, drop packet!");
	}

        return STATUS_SCO_DATA_FAILED;
    }

   int framelen = 0;

   if (plc_enabled) {
       int seq_num = 0;
       int num_lost, seq_code, i;
       seq_code = *((uint8_t *)msbc_frame + SCO_SEQ_OFFSET) >> 4;
       seq_num = seq_code_to_num(seq_code);

       if (seq_num < 0) {
           ALOGE("Bad sequence code!: %x\n", seq_code);
           return STATUS_SCO_DATA_FAILED;
       }

       /* Perform PLC for lost packets */
       num_lost = (seq_num - last_seq_num - 1 + NUM_SEQ_CODES) % NUM_SEQ_CODES;
       for (i = 0; i < num_lost; i++) {
           ALOGE("Lost packet detected! Performing packet loss concealment...\n");
           framelen = sbc_decode(&sbc, indices0, sizeof(indices0), pcm_buf, DECODE_BUF_SIZE, out_data_len);
        }

        /* Update seq num */
        last_seq_num = seq_num;
    }

    /* Process received good frame */
    framelen = sbc_decode(&sbc, msbc_data, msbc_data_len, pcm_buf, DECODE_BUF_SIZE, out_data_len);
    if (framelen > 0) {
        ALOGI(" sbc_decode len : %d framelen : %d \n",*out_data_len,framelen);
    } else {
        ALOGE("Bad frame encountered during decoding\n");
        ret = STATUS_SCO_DATA_FAILED;
    }

    return ret;
}





