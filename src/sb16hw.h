/*++

Module Name:
    sb16hw.h

Abstract:
    Register and command definitions for the Creative Sound Blaster 16
    (DSP 4.xx, CT1745 mixer).

--*/

#ifndef _SB16HW_H_
#define _SB16HW_H_

//
// DSP register offsets from the base port (0x220, 0x240, 0x260, 0x280).
//
#define DSP_REG_MIXER_ADDR      0x04
#define DSP_REG_MIXER_DATA      0x05
#define DSP_REG_RESET           0x06
#define DSP_REG_READ            0x0A
#define DSP_REG_WRITE           0x0C    // write: data/command, read: bit 7 = busy
#define DSP_REG_DATA_AVAIL      0x0E    // bit 7 = data available, read acks 8-bit IRQ
#define DSP_REG_ACK16           0x0F    // read acks 16-bit IRQ

#define SB16_PORT_RANGE         16

//
// DSP commands.
//
#define DSP_CMD_SET_OUTPUT_RATE 0x41
#define DSP_CMD_SET_INPUT_RATE  0x42
#define DSP_CMD_16BIT_OUT_AI    0xB6    // 16-bit, D/A, auto-init, FIFO on
#define DSP_CMD_16BIT_IN_AI     0xBE    // 16-bit, A/D, auto-init, FIFO on
#define DSP_CMD_8BIT_OUT_AI     0xC6    // 8-bit, D/A, auto-init, FIFO on
#define DSP_CMD_8BIT_IN_AI      0xCE    // 8-bit, A/D, auto-init, FIFO on
#define DSP_CMD_PAUSE_8BIT      0xD0
#define DSP_CMD_SPEAKER_ON      0xD1
#define DSP_CMD_SPEAKER_OFF     0xD3
#define DSP_CMD_CONTINUE_8BIT   0xD4
#define DSP_CMD_PAUSE_16BIT     0xD5
#define DSP_CMD_CONTINUE_16BIT  0xD6
#define DSP_CMD_EXIT_AI_16BIT   0xD9
#define DSP_CMD_EXIT_AI_8BIT    0xDA
#define DSP_CMD_GET_VERSION     0xE1

#define DSP_MODE_SIGNED         0x10
#define DSP_MODE_STEREO         0x20

#define DSP_RESET_ACK           0xAA

//
// CT1745 mixer registers.
//
#define MIX_RESET               0x00
#define MIX_MASTER_L            0x30
#define MIX_MASTER_R            0x31
#define MIX_VOICE_L             0x32
#define MIX_VOICE_R             0x33
#define MIX_MIDI_L              0x34
#define MIX_MIDI_R              0x35
#define MIX_CD_L                0x36
#define MIX_CD_R                0x37
#define MIX_LINE_L              0x38
#define MIX_LINE_R              0x39
#define MIX_MIC                 0x3A
#define MIX_PCSPEAKER           0x3B
#define MIX_OUTPUT_SWITCHES     0x3C
#define MIX_INPUT_L_SWITCHES    0x3D
#define MIX_INPUT_R_SWITCHES    0x3E
#define MIX_INPUT_GAIN_L        0x3F
#define MIX_INPUT_GAIN_R        0x40
#define MIX_OUTPUT_GAIN_L       0x41
#define MIX_OUTPUT_GAIN_R       0x42
#define MIX_AGC                 0x43
#define MIX_TREBLE_L            0x44
#define MIX_TREBLE_R            0x45
#define MIX_BASS_L              0x46
#define MIX_BASS_R              0x47
#define MIX_IRQ_SELECT          0x80
#define MIX_DMA_SELECT          0x81
#define MIX_IRQ_STATUS          0x82
// Interrupt mask (later CT1745 revisions; emulated by 86Box): bit 0 = 8-bit
// DMA, bit 1 = 16-bit DMA, bit 2 = MPU-401; 1 = enabled. Reset value FFh.
#define MIX_IRQ_MASK            0x83

#define MIX_FIRST_SAVED         MIX_MASTER_L
#define MIX_LAST_SAVED          MIX_BASS_R

// Output switch bits (register 0x3C).
#define OUTSW_MIC               0x01
#define OUTSW_CD_R              0x02
#define OUTSW_CD_L              0x04
#define OUTSW_LINE_R            0x08
#define OUTSW_LINE_L            0x10

// Input switch bits (registers 0x3D / 0x3E).
#define INSW_MIC                0x01
#define INSW_CD_R               0x02
#define INSW_CD_L               0x04
#define INSW_LINE_R             0x08
#define INSW_LINE_L             0x10
#define INSW_MIDI_R             0x20
#define INSW_MIDI_L             0x40

// Interrupt status bits (register 0x82).
#define IRQSTAT_8BIT            0x01
#define IRQSTAT_16BIT           0x02
#define IRQSTAT_MPU401          0x04

#endif // _SB16HW_H_
