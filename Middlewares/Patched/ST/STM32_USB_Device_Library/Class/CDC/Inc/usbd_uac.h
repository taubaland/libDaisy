/* USB Audio Class 1.0 function (2 in / 2 out, 16-bit, 48 kHz) that rides along
 * with the MIDI function in the patched CDC class. Playback (host -> device) is
 * asynchronous with a feedback endpoint; record (device -> host) is
 * asynchronous with variable packet sizes. */
#ifndef USBD_UAC_H
#define USBD_UAC_H

#include <stddef.h>
#include "usbd_def.h"

#ifdef __cplusplus
extern "C" {
#endif

#define UAC_OUT_EP 0x02U /* host -> device audio */
#define UAC_IN_EP  0x82U /* device -> host audio */
#define UAC_FB_EP  0x83U /* feedback for UAC_OUT_EP */
#define UAC_ITF_PLAY 1U
#define UAC_ITF_REC  2U
#define UAC_RATE 48000U
#define UAC_MAX_PACKET 200U

void    uac_init(USBD_HandleTypeDef* pdev);
void    uac_deinit(USBD_HandleTypeDef* pdev);
/* Returns 1 if the request was handled (result in *ret). */
int     uac_setup(USBD_HandleTypeDef* pdev, USBD_SetupReqTypedef* req, uint8_t* ret);
uint8_t uac_data_in(USBD_HandleTypeDef* pdev, uint8_t epnum);
uint8_t uac_data_out(USBD_HandleTypeDef* pdev, uint8_t epnum);
uint8_t uac_sof(USBD_HandleTypeDef* pdev);
uint8_t uac_iso_in_incomplete(USBD_HandleTypeDef* pdev, uint8_t epnum);
uint8_t uac_iso_out_incomplete(USBD_HandleTypeDef* pdev, uint8_t epnum);

/* Application side (audio interrupt). Both are safe to call at any time. */
int    UsbAudio_PlaybackActive(void);
int    UsbAudio_RecordActive(void);
/* Fills l/r with up to n frames from the host; returns frames written. The
 * caller zero-fills the remainder. */
size_t UsbAudio_Read(float* l, float* r, size_t n);
void   UsbAudio_DebugWrite(void);
void   UsbAudio_Write(const float* l, const float* r, size_t n);

#ifdef __cplusplus
}
#endif
#endif
