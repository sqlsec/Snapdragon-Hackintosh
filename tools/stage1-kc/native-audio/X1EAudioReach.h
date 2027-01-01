/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EAudioReach.h — AudioReach APM/PRM GPR packet builders for Lenovo Yoga Slim 7x (X1E80100).
 * Adapted from UniXNU-sheng (package/ShengAudioReach.h, BSD-2-Clause-Patent) with subgraph,
 * module, instance, and CODEC_DMA hardware interface IDs verified directly from this machine's
 * X1E80100-LENOVO-Yoga-Slim7x-tplg.bin topology:
 *   - Playback: Stream SG 0x4002 (WR_SHMEM 0x6010 -> PCM_DEC 0x6011 -> PCM_CNV 0x6012 -> MFC 0x6014)
 *               -> Device SG 0x4005 (MFC 0x6051 -> CODEC_DMA_SINK 0x6052, WSA_CODEC_DMA_RX_0)
 *   - Capture:  Device SG 0x4018 (CODEC_DMA_SOURCE 0x6180, VA_CODEC_DMA_TX_0)
 *               -> Stream SG 0x4004 (MFC 0x6031 -> PCM_CNV 0x6032 -> PCM_ENC 0x6033 -> RD_SHMEM 0x6034)
 */
#ifndef X1E_AUDIOREACH_H
#define X1E_AUDIOREACH_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define X1E_AR_APM_IID              1u
#define X1E_AR_PRM_IID              2u

#define X1E_AR_OP_GRAPH_OPEN        0x01001000u
#define X1E_AR_OP_GRAPH_PREPARE     0x01001001u
#define X1E_AR_OP_GRAPH_START       0x01001002u
#define X1E_AR_OP_GRAPH_STOP        0x01001003u
#define X1E_AR_OP_GRAPH_CLOSE       0x01001004u
#define X1E_AR_OP_SET_CFG           0x01001006u
#define X1E_AR_OP_MEM_MAP           0x0100100Cu
#define X1E_AR_OP_MEM_UNMAP         0x0100100Du
#define X1E_AR_OP_PRM_REQUEST       0x0100100Fu
#define X1E_AR_OP_PRM_RELEASE       0x01001010u

#define X1E_AR_OP_MEM_MAP_DONE      0x02001001u
#define X1E_AR_OP_PRM_REQUEST_DONE  0x02001002u
#define X1E_AR_OP_PRM_RELEASE_DONE  0x02001003u

#define X1E_AR_OP_WRITE             0x0400100Au
#define X1E_AR_OP_READ              0x0400100Bu
#define X1E_AR_OP_EOS_RENDERED      0x05001001u
#define X1E_AR_OP_WRITE_DONE        0x05001004u
#define X1E_AR_OP_READ_DONE         0x05001005u

/* AudioReach module IDs */
#define X1E_AR_MOD_WR_SHMEM         0x07001000u
#define X1E_AR_MOD_RD_SHMEM         0x07001001u
#define X1E_AR_MOD_PCM_CNV          0x07001003u
#define X1E_AR_MOD_PCM_ENC          0x07001004u
#define X1E_AR_MOD_PCM_DEC          0x07001005u
#define X1E_AR_MOD_MFC              0x07001015u
#define X1E_AR_MOD_CODEC_DMA_SINK   0x07001023u
#define X1E_AR_MOD_CODEC_DMA_SOURCE 0x07001024u

/* Yoga Slim 7x verified topology subgraph & module instance IDs */
#define X1E_AR_SG_PLAY              0x4002u
#define X1E_AR_SG_SPEAKER           0x4005u
#define X1E_AR_SG_CAPTURE           0x4004u
#define X1E_AR_SG_MIC               0x4018u

#define X1E_AR_IID_PLAY_SHMEM       0x6010u
#define X1E_AR_IID_PLAY_DEC         0x6011u
#define X1E_AR_IID_PLAY_CNV         0x6012u
#define X1E_AR_IID_PLAY_MFC         0x6014u
#define X1E_AR_IID_SPK_MFC          0x6051u
#define X1E_AR_IID_SPK_DMA          0x6052u

#define X1E_AR_IID_MIC_DMA          0x6180u
#define X1E_AR_IID_CAP_MFC          0x6031u
#define X1E_AR_IID_CAP_CNV          0x6032u
#define X1E_AR_IID_CAP_ENC          0x6033u
#define X1E_AR_IID_CAP_SHMEM        0x6034u

/* Q6PRM hardware blocks & LPASS core MCLK IDs (verified from X1E80100 DT + q6prm.h spec) */
#define X1E_AR_HW_MACRO             1u
#define X1E_AR_HW_DCODEC            2u
#define X1E_AR_CLK_WSA_CORE_MCLK    0x305u
#define X1E_AR_CLK_VA_CORE_MCLK     0x307u
#define X1E_AR_CLK_TX_CORE_MCLK     0x30cu
#define X1E_AR_CLK_WSA2_CORE_MCLK   0x310u

typedef struct {
    uint32_t rate;      /* 48000 Hz */
    uint16_t bits;      /* 16 */
    uint16_t channels;  /* 1 or 2 */
} X1EArFormat;

/* Playback: MultiMedia2 (SG 0x4002) -> WSA_CODEC_DMA_RX_0 (SG 0x4005) */
uint32_t x1e_ar_open_speaker_device(uint8_t *out, uint32_t cap, uint32_t port, uint32_t token);
uint32_t x1e_ar_config_speaker_device(uint8_t *out, uint32_t cap, uint32_t port, uint32_t token,
                                      const X1EArFormat *f, uint32_t channel_mask);
uint32_t x1e_ar_open_playback_stream(uint8_t *out, uint32_t cap, uint32_t port, uint32_t token);
uint32_t x1e_ar_config_playback_stream(uint8_t *out, uint32_t cap, uint32_t port, uint32_t token,
                                       const X1EArFormat *f);
uint32_t x1e_ar_config_playback_shmem(uint8_t *out, uint32_t cap, uint32_t port, uint32_t token,
                                      const X1EArFormat *f);

/* Capture: VA_CODEC_DMA_TX_0 (SG 0x4018) -> MultiMedia4 (SG 0x4004) */
uint32_t x1e_ar_open_mic_device(uint8_t *out, uint32_t cap, uint32_t port, uint32_t token);
uint32_t x1e_ar_config_mic_device(uint8_t *out, uint32_t cap, uint32_t port, uint32_t token,
                                  const X1EArFormat *f, uint32_t channel_mask);
uint32_t x1e_ar_open_capture_stream(uint8_t *out, uint32_t cap, uint32_t port, uint32_t token);
uint32_t x1e_ar_config_capture_stream(uint8_t *out, uint32_t cap, uint32_t port, uint32_t token,
                                      const X1EArFormat *f);

/* Graph lifecycle, shared memory map, data buffers, PRM */
uint32_t x1e_ar_graph_cmd(uint8_t *out, uint32_t cap, uint32_t port, uint32_t token,
                          uint32_t opcode, uint32_t sg);
uint32_t x1e_ar_mem_map(uint8_t *out, uint32_t cap, uint32_t port, uint32_t token,
                        uint64_t address, uint32_t bytes);
uint32_t x1e_ar_mem_unmap(uint8_t *out, uint32_t cap, uint32_t port, uint32_t token, uint32_t handle);
uint32_t x1e_ar_write(uint8_t *out, uint32_t cap, uint32_t port, uint32_t token,
                      uint64_t address, uint32_t handle, uint32_t bytes);
uint32_t x1e_ar_read(uint8_t *out, uint32_t cap, uint32_t port, uint32_t token,
                     uint64_t address, uint32_t handle, uint32_t bytes);
uint32_t x1e_ar_prm_clock(uint8_t *out, uint32_t cap, uint32_t port, uint32_t token,
                          uint32_t clock_id, uint32_t hz, uint32_t attribute);
uint32_t x1e_ar_prm_vote(uint8_t *out, uint32_t cap, uint32_t port, uint32_t token,
                         uint32_t block, int enable);

#if X1E_WCD9385
/* Headphone jack (same as the functions for speakers and built-in microphones, own IDs) */
#define X1E_AR_SG_PHONES_STREAM     0x4003u
#define X1E_AR_SG_PHONES            0x4006u
#define X1E_AR_SG_HSMIC_STREAM      0x4007u
#define X1E_AR_SG_HSMIC             0x4010u
uint32_t x1e_ar_open_phones_device(uint8_t *out, uint32_t cap, uint32_t port, uint32_t token);
uint32_t x1e_ar_config_phones_device(uint8_t *out, uint32_t cap, uint32_t port, uint32_t token, const X1EArFormat *f, uint32_t channel_mask);
uint32_t x1e_ar_open_phones_stream(uint8_t *out, uint32_t cap, uint32_t port, uint32_t token);
uint32_t x1e_ar_config_phones_stream(uint8_t *out, uint32_t cap, uint32_t port, uint32_t token, const X1EArFormat *f);
uint32_t x1e_ar_config_phones_shmem(uint8_t *out, uint32_t cap, uint32_t port, uint32_t token, const X1EArFormat *f);
uint32_t x1e_ar_write_phones(uint8_t *out, uint32_t cap, uint32_t port, uint32_t token, uint64_t address, uint32_t handle, uint32_t bytes);
uint32_t x1e_ar_open_hsmic_device(uint8_t *out, uint32_t cap, uint32_t port, uint32_t token);
uint32_t x1e_ar_config_hsmic_device(uint8_t *out, uint32_t cap, uint32_t port, uint32_t token, const X1EArFormat *f, uint32_t channel_mask);
uint32_t x1e_ar_open_hsmic_stream(uint8_t *out, uint32_t cap, uint32_t port, uint32_t token);
uint32_t x1e_ar_config_hsmic_stream(uint8_t *out, uint32_t cap, uint32_t port, uint32_t token, const X1EArFormat *f);
uint32_t x1e_ar_read_hsmic(uint8_t *out, uint32_t cap, uint32_t port, uint32_t token, uint64_t address, uint32_t handle, uint32_t bytes);
#endif

typedef struct {
    uint32_t opcode, token, src_port;
    uint32_t result_opcode, status;
    uint32_t handle;
    uint64_t address;
    uint32_t data_bytes;
} X1EArAnswer;

enum {
    X1EArUnknown = 0,
    X1EArBasicResult = 1,
    X1EArMapped = 2,
    X1EArWriteDone = 3,
    X1EArReadDone = 4,
    X1EArFrameworkState = 5,
    X1EArPrmDone = 6,
    X1EArBad = -1
};

int x1e_ar_parse(const uint8_t *in, uint32_t length, X1EArAnswer *a);

#ifdef __cplusplus
}
#endif
#endif
