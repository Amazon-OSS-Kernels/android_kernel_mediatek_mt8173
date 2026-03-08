/*
 * Copyright (C) 2012 Amazon.com Inc. or its affiliates.  All rights reserved.
 *
 */

#define SCO_SEQ_OFFSET      1
#define MSBC_SYNC_OFFSET    2
#define MSBC_SYNC_CODE      0xAD
#define SAMPLING_FREQ       16000
#define BYTES_PER_SAMPLE    2
#define DECODE_BUF_SIZE     256

#define SYSTEM_PROPERTY_DECODE  "btremoted.decode.enabled"
#define SYSTEM_PROPERTY_PLC     "btremoted.plc.enabled"
#define SYSTEM_PROPERTY_TRIM    "btremoted.trim_length"

int handle_msbc_data(unsigned char *msbc_sco_frm, unsigned int in_data_len, unsigned char *pcm_buf, unsigned int *out_data_len);
void be_to_le(unsigned char *buf, int len);
void init_sbc_decoder();



