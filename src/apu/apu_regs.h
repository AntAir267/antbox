/*
 * MCPX APU register map: the APU's MMIO block (NV_PAPU_*), the front end's
 * methods (NV1BA0_PIO_*), the voice structure the voice processor reads from
 * memory (NV_PAVS_*), and the sizes AntBox's APU code is built on.
 *
 * AntBox's own file (MIT, see LICENSE). Register offsets, field masks and
 * sizes are hardware facts; the names follow NVIDIA's NV_P<block>_<register>
 * convention, as the toolkit's APU code has always spelt them. This file was
 * generated on 2026-12-09 from the set of names AntBox uses; every value is
 * equal, and of the same C type, to the xemu-derived register file it
 * replaces [verified: tests/apu_regs_check, one static assertion per name].
 * Only names something uses are here; add others as they are needed, citing
 * the source of each value.
 */
#ifndef MCPX_APU_REGS_H
#define MCPX_APU_REGS_H

/* ---- Sizes and limits ------------------------------------------------- */
#define ADPCM_MAX_BLOCKS                                    0x20
#define ADPCM_SAMPLES_PER_BLOCK                             64
#define EP_FRAME_US                                         5333
#define GP_DSP_MIXBUF_BASE                                  0x1400
#define HRTF_ENTRY_COUNT                                    128
#define HRTF_NULL_HANDLE                                    0xFFFF
#define MCPX_HW_MAX_3D_VOICES                               64
#define MCPX_HW_MAX_SSL_PRDS                                8192
#define MCPX_HW_MAX_VOICES                                  256
#define MCPX_HW_NOTIFIER_BASE_OFFSET                        0x02
#define MCPX_HW_SSLS_PER_VOICE                              2
#define NUM_MIXBINS                                         32
#define NUM_SAMPLES_PER_FRAME                               32
#define NV_PAVS_SIZE                                        0x80
#define NV_PSGE_SIZE                                        0x08
#define SE2FE_IDLE_VOICE                                    0x8000

/* Notifier slots: each voice owns MCPX_HW_NOTIFIER_COUNT 16-byte slots after
 * MCPX_HW_NOTIFIER_BASE_OFFSET global ones; the first two report "SSL A/B
 * done". */
enum {
    MCPX_HW_NOTIFIER_SSLA_DONE = 0,
    MCPX_HW_NOTIFIER_SSLB_DONE = 1,
    MCPX_HW_NOTIFIER_COUNT     = 4
};

/* ---- The APU's MMIO block (offsets from its base; fields follow each
 * register they belong to) ---------------------------------------------- */
#define NV_PAPU_CVL2D                                       0x2058
#define NV_PAPU_CVL3D                                       0x2064
#define NV_PAPU_CVLMP                                       0x2070
#define NV_PAPU_FEAV                                        0x1118
#define NV_PAPU_FEAV_LST                                    0x00030000
#define NV_PAPU_FEAV_VALUE                                  0xFFFF
#define NV_PAPU_FECTL                                       0x1100
#define NV_PAPU_FECTL_FEMETHMODE                            0xE0
#define NV_PAPU_FECTL_FEMETHMODE_FREE_RUNNING               0x00
#define NV_PAPU_FECTL_FEMETHMODE_HALTED                     0x80
#define NV_PAPU_FECTL_FEMETHMODE_TRAPPED                    0xE0
#define NV_PAPU_FECTL_FETRAPREASON                          0x0F00
#define NV_PAPU_FECTL_FETRAPREASON_REQUESTED                0x0F00
#define NV_PAPU_FECV                                        0x1110
#define NV_PAPU_FEDECMETH                                   0x1300
#define NV_PAPU_FEDECPARAM                                  0x1304
#define NV_PAPU_FEMEMADDR                                   0x1324
#define NV_PAPU_FEMEMDATA                                   0x1334
#define NV_PAPU_FENADDR                                     0x115C
#define NV_PAPU_FETFORCE1                                   0x1504
#define NV_PAPU_FETFORCE1_SE2FE_IDLE_VOICE                  0x8000
#define NV_PAPU_GPSADDR                                     0x2040
#define NV_PAPU_GPSMAXSGE                                   0x20D4
#define NV_PAPU_IEN                                         0x1004
#define NV_PAPU_ISTS                                        0x1000
#define NV_PAPU_ISTS_FENINTSTS                              0x20
#define NV_PAPU_ISTS_FETINTSTS                              0x10
#define NV_PAPU_ISTS_FEVINTSTS                              0x40
#define NV_PAPU_ISTS_GINTSTS                                0x01
#define NV_PAPU_NVL2D                                       0x205C
#define NV_PAPU_NVL3D                                       0x2068
#define NV_PAPU_NVLMP                                       0x2074
#define NV_PAPU_SECTL                                       0x2000
#define NV_PAPU_SECTL_XCNTMODE                              0x18
#define NV_PAPU_SECTL_XCNTMODE_OFF                          0x00
#define NV_PAPU_SECTL_XCNTMODE_ON                           0x08
#define NV_PAPU_TVL2D                                       0x2054
#define NV_PAPU_TVL3D                                       0x2060
#define NV_PAPU_TVLMP                                       0x206C
#define NV_PAPU_VPSGEADDR                                   0x2030
#define NV_PAPU_VPSSLADDR                                   0x2034
#define NV_PAPU_VPVADDR                                     0x202C
#define NV_PAPU_XGSCNT                                      0x200C

/* ---- Front-end methods (offsets in the PIO window) -------------------- */
#define NV1BA0_NOTIFICATION_STATUS_DONE_SUCCESS             0x01
#define NV1BA0_PIO_FREE                                     0x10
#define NV1BA0_PIO_SYNC                                     0x0104
#define NV1BA0_PIO_SYNC_NOTIFY                              2
#define NV1BA0_PIO_LIST_PROCESSING                          0x010C
#define NV1BA0_PIO_SET_ANTECEDENT_VOICE                     0x0120
#define NV1BA0_PIO_SET_ANTECEDENT_VOICE_LIST_INHERIT        0x00
#define NV1BA0_PIO_SET_CURRENT_HRTF_ENTRY                   0x0160
#define NV1BA0_PIO_SET_CURRENT_HRTF_ENTRY_HANDLE            0xFFFF
#define NV1BA0_PIO_SET_CURRENT_INBUF_SGE                    0x0804
#define NV1BA0_PIO_SET_CURRENT_INBUF_SGE_HANDLE             0xFFFFFFFFu
#define NV1BA0_PIO_SET_CURRENT_INBUF_SGE_OFFSET             0x0808
#define NV1BA0_PIO_SET_CURRENT_INBUF_SGE_OFFSET_PARAMETER   0xFFFFF000u
#define NV1BA0_PIO_SET_CURRENT_OUTBUF_SGE                   0x1800
#define NV1BA0_PIO_SET_CURRENT_OUTBUF_SGE_HANDLE            0xFFFFFFFFu
#define NV1BA0_PIO_SET_CURRENT_OUTBUF_SGE_OFFSET            0x1808
#define NV1BA0_PIO_SET_CURRENT_SSL                          0x0190
#define NV1BA0_PIO_SET_CURRENT_VOICE                        0x02F8
#define NV1BA0_PIO_SET_HRIR                                 0x0400
#define NV1BA0_PIO_SET_HRIR_LEFT0                           0xFF
#define NV1BA0_PIO_SET_HRIR_LEFT1                           0x00FF0000
#define NV1BA0_PIO_SET_HRIR_RIGHT0                          0xFF00
#define NV1BA0_PIO_SET_HRIR_RIGHT1                          0xFF000000u
#define NV1BA0_PIO_SET_HRIR_X                               0x043C
#define NV1BA0_PIO_SET_HRIR_X_ITD                           0xFFFF0000u
#define NV1BA0_PIO_SET_HRIR_X_LEFT30                        0xFF
#define NV1BA0_PIO_SET_HRIR_X_RIGHT30                       0xFF00
#define NV1BA0_PIO_SET_HRTF_HEADROOM                        0x0280
#define NV1BA0_PIO_SET_HRTF_HEADROOM_AMOUNT                 0x07
#define NV1BA0_PIO_SET_HRTF_SUBMIXES                        0x02C0
#define NV1BA0_PIO_SET_SSL_SEGMENT_LENGTH                   0x0604
#define NV1BA0_PIO_SET_SSL_SEGMENT_OFFSET                   0x0600
#define NV1BA0_PIO_SET_SUBMIX_HEADROOM                      0x0200
#define NV1BA0_PIO_SET_SUBMIX_HEADROOM_AMOUNT               0x07
#define NV1BA0_PIO_SET_VOICE_BUF_CBO                        0x03D8
#define NV1BA0_PIO_SET_VOICE_CFG_BUF_BASE                   0x03A0
#define NV1BA0_PIO_SET_VOICE_CFG_BUF_EBO                    0x03DC
#define NV1BA0_PIO_SET_VOICE_CFG_BUF_LBO                    0x03A4
#define NV1BA0_PIO_SET_VOICE_CFG_ENV0                       0x0308
#define NV1BA0_PIO_SET_VOICE_CFG_ENV1                       0x0310
#define NV1BA0_PIO_SET_VOICE_CFG_ENVA                       0x030C
#define NV1BA0_PIO_SET_VOICE_CFG_ENVF                       0x0314
#define NV1BA0_PIO_SET_VOICE_CFG_FMT                        0x0304
#define NV1BA0_PIO_SET_VOICE_CFG_MISC                       0x0318
#define NV1BA0_PIO_SET_VOICE_CFG_VBIN                       0x0300
#define NV1BA0_PIO_SET_VOICE_LFO_ENV                        0x036C
#define NV1BA0_PIO_SET_VOICE_SSL_A                          0x0320
#define NV1BA0_PIO_SET_VOICE_SSL_A_BASE                     0xFFFFFF00u
#define NV1BA0_PIO_SET_VOICE_SSL_A_COUNT                    0xFF
#define NV1BA0_PIO_SET_VOICE_SSL_B                          0x035C
#define NV1BA0_PIO_SET_VOICE_TAR_FCA                        0x0374
#define NV1BA0_PIO_SET_VOICE_TAR_FCB                        0x0378
#define NV1BA0_PIO_SET_VOICE_TAR_HRTF                       0x031C
#define NV1BA0_PIO_SET_VOICE_TAR_PITCH                      0x037C
#define NV1BA0_PIO_SET_VOICE_TAR_PITCH_STEP                 0xFFFF0000u
#define NV1BA0_PIO_SET_VOICE_TAR_VOLA                       0x0360
#define NV1BA0_PIO_SET_VOICE_TAR_VOLB                       0x0364
#define NV1BA0_PIO_SET_VOICE_TAR_VOLC                       0x0368
#define NV1BA0_PIO_VOICE_LOCK                               0x02FC
#define NV1BA0_PIO_VOICE_OFF                                0x0128
#define NV1BA0_PIO_VOICE_OFF_HANDLE                         0xFFFF
#define NV1BA0_PIO_VOICE_ON                                 0x0124
#define NV1BA0_PIO_VOICE_ON_ENVA                            0xF0000000u
#define NV1BA0_PIO_VOICE_ON_ENVF                            0x0F000000
#define NV1BA0_PIO_VOICE_ON_HANDLE                          0xFFFF
#define NV1BA0_PIO_VOICE_PAUSE                              0x0140
#define NV1BA0_PIO_VOICE_PAUSE_ACTION                       0x00040000
#define NV1BA0_PIO_VOICE_PAUSE_HANDLE                       0xFFFF
#define NV1BA0_PIO_VOICE_RELEASE                            0x012C

/* ---- The voice structure in memory (byte offsets in one voice, then the
 * fields of each word) --------------------------------------------------- */
#define NV_PAVS_VOICE_CFG_ENV0                              0x08
#define NV_PAVS_VOICE_CFG_ENV0_EA_ATTACKRATE                0x0FFF
#define NV_PAVS_VOICE_CFG_ENV0_EA_DELAYTIME                 0x00FFF000
#define NV_PAVS_VOICE_CFG_ENV0_EF_PITCHSCALE                0xFF000000u
#define NV_PAVS_VOICE_CFG_ENV1                              0x10
#define NV_PAVS_VOICE_CFG_ENV1_EF_FCSCALE                   0xFF000000u
#define NV_PAVS_VOICE_CFG_ENVA                              0x0C
#define NV_PAVS_VOICE_CFG_ENVA_EA_DECAYRATE                 0x0FFF
#define NV_PAVS_VOICE_CFG_ENVA_EA_HOLDTIME                  0x00FFF000
#define NV_PAVS_VOICE_CFG_ENVA_EA_SUSTAINLEVEL              0xFF000000u
#define NV_PAVS_VOICE_CFG_ENVF                              0x14
#define NV_PAVS_VOICE_CFG_FMT                               0x04
#define NV_PAVS_VOICE_CFG_FMT_CLEAR_MIX                     0x04000000
#define NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE                0xC0000000u
#define NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_ADPCM          0x02
#define NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_B16            0x01
#define NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_B32            0x03
#define NV_PAVS_VOICE_CFG_FMT_DATA_TYPE                     0x01000000
#define NV_PAVS_VOICE_CFG_FMT_HEADROOM                      0xE000
#define NV_PAVS_VOICE_CFG_FMT_LOOP                          0x02000000
#define NV_PAVS_VOICE_CFG_FMT_MULTIPASS                     0x00200000
#define NV_PAVS_VOICE_CFG_FMT_MULTIPASS_BIN                 0x001F0000
#define NV_PAVS_VOICE_CFG_FMT_PERSIST                       0x00800000
#define NV_PAVS_VOICE_CFG_FMT_SAMPLES_PER_BLOCK             0x001F0000
#define NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE                   0x30000000
#define NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S16               0x01
#define NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S24               0x02
#define NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S32               0x03
#define NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_U8                0x00
#define NV_PAVS_VOICE_CFG_FMT_STEREO                        0x08000000
#define NV_PAVS_VOICE_CFG_FMT_V6BIN                         0x1F
#define NV_PAVS_VOICE_CFG_FMT_V7BIN                         0x03E0
#define NV_PAVS_VOICE_CFG_HRTF_TARGET                       0x1C
#define NV_PAVS_VOICE_CFG_HRTF_TARGET_HANDLE                0xFFFF
#define NV_PAVS_VOICE_CFG_MISC                              0x18
#define NV_PAVS_VOICE_CFG_MISC_EF_RELEASERATE               0x0FFF
#define NV_PAVS_VOICE_CFG_MISC_FMODE                        0x00030000
#define NV_PAVS_VOICE_CFG_VBIN                              0x00
#define NV_PAVS_VOICE_CFG_VBIN_V0BIN                        0x1F
#define NV_PAVS_VOICE_CFG_VBIN_V1BIN                        0x03E0
#define NV_PAVS_VOICE_CFG_VBIN_V2BIN                        0x7C00
#define NV_PAVS_VOICE_CFG_VBIN_V3BIN                        0x001F0000
#define NV_PAVS_VOICE_CFG_VBIN_V4BIN                        0x03E00000
#define NV_PAVS_VOICE_CFG_VBIN_V5BIN                        0x7C000000
#define NV_PAVS_VOICE_CUR_ECNT                              0x34
#define NV_PAVS_VOICE_CUR_ECNT_EACOUNT                      0xFFFF
#define NV_PAVS_VOICE_CUR_ECNT_EFCOUNT                      0xFFFF0000u
#define NV_PAVS_VOICE_CUR_PSH_SAMPLE                        0x24
#define NV_PAVS_VOICE_CUR_PSH_SAMPLE_LBO                    0x00FFFFFF
#define NV_PAVS_VOICE_CUR_PSL_START                         0x20
#define NV_PAVS_VOICE_CUR_PSL_START_BA                      0x00FFFFFF
#define NV_PAVS_VOICE_PAR_NEXT                              0x5C
#define NV_PAVS_VOICE_PAR_NEXT_EBO                          0x00FFFFFF
#define NV_PAVS_VOICE_PAR_NEXT_EFLVL                        0xFF000000u
#define NV_PAVS_VOICE_PAR_OFFSET                            0x58
#define NV_PAVS_VOICE_PAR_OFFSET_CBO                        0x00FFFFFF
#define NV_PAVS_VOICE_PAR_OFFSET_EALVL                      0xFF000000u
#define NV_PAVS_VOICE_PAR_STATE                             0x54
#define NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE                0x00200000
#define NV_PAVS_VOICE_PAR_STATE_EACUR                       0xF0000000u
#define NV_PAVS_VOICE_PAR_STATE_EFCUR                       0x0F000000
#define NV_PAVS_VOICE_PAR_STATE_EFCUR_ATTACK                0x02
#define NV_PAVS_VOICE_PAR_STATE_EFCUR_DECAY                 0x04
#define NV_PAVS_VOICE_PAR_STATE_EFCUR_DELAY                 0x01
#define NV_PAVS_VOICE_PAR_STATE_EFCUR_FORCE_RELEASE         0x07
#define NV_PAVS_VOICE_PAR_STATE_EFCUR_HOLD                  0x03
#define NV_PAVS_VOICE_PAR_STATE_EFCUR_OFF                   0x00
#define NV_PAVS_VOICE_PAR_STATE_EFCUR_RELEASE               0x06
#define NV_PAVS_VOICE_PAR_STATE_EFCUR_SUSTAIN               0x05
#define NV_PAVS_VOICE_PAR_STATE_NEW_VOICE                   0x00100000
#define NV_PAVS_VOICE_PAR_STATE_PAUSED                      0x00040000
#define NV_PAVS_VOICE_TAR_FCA                               0x74
#define NV_PAVS_VOICE_TAR_FCB                               0x78
#define NV_PAVS_VOICE_TAR_LFO_ENV                           0x6C
#define NV_PAVS_VOICE_TAR_LFO_ENV_EA_RELEASERATE            0x0FFF
#define NV_PAVS_VOICE_TAR_PITCH_LINK                        0x7C
#define NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE      0xFFFF
#define NV_PAVS_VOICE_TAR_PITCH_LINK_PITCH                  0xFFFF0000u
#define NV_PAVS_VOICE_TAR_VOLA                              0x60
#define NV_PAVS_VOICE_TAR_VOLA_VOLUME0                      0xFFF0
#define NV_PAVS_VOICE_TAR_VOLA_VOLUME1                      0xFFF00000u
#define NV_PAVS_VOICE_TAR_VOLA_VOLUME6_B3_0                 0x0F
#define NV_PAVS_VOICE_TAR_VOLA_VOLUME7_B3_0                 0x000F0000
#define NV_PAVS_VOICE_TAR_VOLB                              0x64
#define NV_PAVS_VOICE_TAR_VOLB_VOLUME2                      0xFFF0
#define NV_PAVS_VOICE_TAR_VOLB_VOLUME3                      0xFFF00000u
#define NV_PAVS_VOICE_TAR_VOLB_VOLUME6_B7_4                 0x0F
#define NV_PAVS_VOICE_TAR_VOLB_VOLUME7_B7_4                 0x000F0000
#define NV_PAVS_VOICE_TAR_VOLC                              0x68
#define NV_PAVS_VOICE_TAR_VOLC_VOLUME4                      0xFFF0
#define NV_PAVS_VOICE_TAR_VOLC_VOLUME5                      0xFFF00000u
#define NV_PAVS_VOICE_TAR_VOLC_VOLUME6_B11_8                0x0F
#define NV_PAVS_VOICE_TAR_VOLC_VOLUME7_B11_8                0x000F0000

#endif /* MCPX_APU_REGS_H */
