#include "usbd_uac.h"
#include "usbd_core.h"
#include "usbd_ctlreq.h"
#include <string.h>

#define RING_FRAMES 1024U /* power of two */
#define RING_MASK   (RING_FRAMES - 1U)
#define PLAY_TARGET 256
#define REC_TARGET  192
#define PLAY_PRIME  PLAY_TARGET
#define FB_PERIOD   8U /* SOFs between feedback updates (bRefresh = 3) */

static int16_t           play_ring[RING_FRAMES * 2];
static int16_t           rec_ring[RING_FRAMES * 2];
static volatile uint32_t play_wr, play_rd, rec_wr, rec_rd;
static volatile uint8_t  play_on, rec_on, play_primed;
static volatile uint8_t  in_busy, fb_busy;
/* A host that never reads the feedback endpoint (Windows' UAC 1.0 driver may
 * not) leaves every feedback packet unsent, and queueing one in the SOF handler
 * costs the record packet queued in the same frame. So stop offering feedback
 * once FB_GIVE_UP packets have gone unread without one ever being read. */
#define FB_GIVE_UP 3U
static volatile uint8_t fb_seen, fb_miss;
static uint8_t           alt[4];
static uint32_t          sof_n;
static volatile uint32_t dbg[8];
static int32_t           play_avg_x16, rec_avg_x16; /* EMA of fill, x16 */

__ALIGN_BEGIN static uint8_t rx_buf[UAC_MAX_PACKET + 4] __ALIGN_END;
__ALIGN_BEGIN static uint8_t tx_buf[UAC_MAX_PACKET + 4] __ALIGN_END;
__ALIGN_BEGIN static uint8_t fb_buf[4] __ALIGN_END;

static void set_feedback(int32_t fill_x16)
{
    /* Frames per ms in 10.14. Ask for more when the ring is below target. */
    int32_t err = PLAY_TARGET * 16 - fill_x16; /* x16 */
    int32_t corr = (err * 16384) / (16 * 2048); /* 10.14 units */
    if(corr > 8192)
        corr = 8192;
    if(corr < -8192)
        corr = -8192;
    uint32_t v = 48U * 16384U + (uint32_t)corr;
    fb_buf[0]  = (uint8_t)v;
    fb_buf[1]  = (uint8_t)(v >> 8);
    fb_buf[2]  = (uint8_t)(v >> 16);
}

void uac_init(USBD_HandleTypeDef* pdev)
{
    (void)pdev;
    memset(alt, 0, sizeof alt);
    play_on = rec_on = play_primed = in_busy = fb_busy = 0;
    fb_seen = fb_miss = 0;
    play_wr = play_rd = rec_wr = rec_rd = 0;
    set_feedback(PLAY_TARGET * 16);
}

static void close_play(USBD_HandleTypeDef* pdev)
{
    if(play_on)
    {
        USBD_LL_CloseEP(pdev, UAC_OUT_EP);
        USBD_LL_CloseEP(pdev, UAC_FB_EP);
    }
    play_on = play_primed = fb_busy = 0;
    fb_seen = fb_miss = 0;
}

static void close_rec(USBD_HandleTypeDef* pdev)
{
    if(rec_on)
        USBD_LL_CloseEP(pdev, UAC_IN_EP);
    rec_on = in_busy = 0;
}

void uac_deinit(USBD_HandleTypeDef* pdev)
{
    close_play(pdev);
    close_rec(pdev);
}

int uac_setup(USBD_HandleTypeDef* pdev, USBD_SetupReqTypedef* req, uint8_t* ret)
{
    uint8_t itf = LOBYTE(req->wIndex);
    if((req->bmRequest & USB_REQ_TYPE_MASK) == USB_REQ_TYPE_CLASS)
    {
        /* No audio controls are advertised. */
        USBD_CtlError(pdev, req);
        *ret = USBD_FAIL;
        return 1;
    }
    if((req->bmRequest & USB_REQ_TYPE_MASK) != USB_REQ_TYPE_STANDARD)
        return 0;
    if(req->bRequest == USB_REQ_SET_INTERFACE && itf < 4)
    {
        uint8_t a = LOBYTE(req->wValue);
        *ret      = USBD_OK;
        if(itf == UAC_ITF_PLAY)
        {
            close_play(pdev);
            if(a == 1)
            {
                USBD_LL_OpenEP(pdev, UAC_OUT_EP, USBD_EP_TYPE_ISOC, UAC_MAX_PACKET);
                USBD_LL_OpenEP(pdev, UAC_FB_EP, USBD_EP_TYPE_ISOC, 3);
                play_wr = play_rd = 0;
                play_primed       = 0;
                play_avg_x16      = PLAY_TARGET * 16;
                set_feedback(play_avg_x16);
                play_on = 1;
                USBD_LL_PrepareReceive(pdev, UAC_OUT_EP, rx_buf, UAC_MAX_PACKET);
            }
            alt[itf] = a;
        }
        else if(itf == UAC_ITF_REC)
        {
            close_rec(pdev);
            if(a == 1)
            {
                USBD_LL_OpenEP(pdev, UAC_IN_EP, USBD_EP_TYPE_ISOC, UAC_MAX_PACKET);
                rec_wr = rec_rd = 0;
                rec_avg_x16     = REC_TARGET * 16;
                rec_on          = 1;
            }
            alt[itf] = a;
        }
        return 1;
    }
    if(req->bRequest == USB_REQ_GET_INTERFACE && itf < 4)
    {
        USBD_CtlSendData(pdev, &alt[itf], 1U);
        *ret = USBD_OK;
        return 1;
    }
    return 0;
}


static uint32_t last_out_sof;

static void send_rec(USBD_HandleTypeDef* pdev)
{
    int32_t  fill = (int32_t)(rec_wr - rec_rd);
    uint32_t n    = 48;
    if(rec_avg_x16 > (REC_TARGET + 16) * 16)
        n = 49;
    else if(rec_avg_x16 < (REC_TARGET - 16) * 16)
        n = 47;
    int16_t* d = (int16_t*)tx_buf;
    if((uint32_t)fill >= n)
    {
        uint32_t rd = rec_rd;
        for(uint32_t i = 0; i < n; i++, rd++)
        {
            d[i * 2]     = rec_ring[(rd & RING_MASK) * 2];
            d[i * 2 + 1] = rec_ring[(rd & RING_MASK) * 2 + 1];
        }
        rec_rd = rd;
    }
    else
        memset(tx_buf, 0, n * 4U);
    in_busy = 1;
    if(USBD_LL_Transmit(pdev, UAC_IN_EP, tx_buf, n * 4U) != USBD_OK)
        in_busy = 0;
}


static void rearm_out(USBD_HandleTypeDef* pdev)
{
    dbg[4]++;
    USBD_LL_CloseEP(pdev, UAC_OUT_EP);
    USBD_LL_OpenEP(pdev, UAC_OUT_EP, USBD_EP_TYPE_ISOC, UAC_MAX_PACKET);
    USBD_LL_PrepareReceive(pdev, UAC_OUT_EP, rx_buf, UAC_MAX_PACKET);
}

uint8_t uac_data_out(USBD_HandleTypeDef* pdev, uint8_t epnum)
{
    if((epnum & 0xFU) != (UAC_OUT_EP & 0xFU))
        return USBD_OK;
    uint32_t len    = USBD_LL_GetRxDataSize(pdev, epnum);
    dbg[0]++;
    last_out_sof = sof_n;
    uint32_t frames = len / 4U;
    uint32_t wr     = play_wr;
    uint32_t space  = RING_FRAMES - (wr - play_rd);
    if(frames > space)
        frames = space;
    const int16_t* s = (const int16_t*)rx_buf;
    for(uint32_t i = 0; i < frames; i++, wr++)
    {
        play_ring[(wr & RING_MASK) * 2]     = s[i * 2];
        play_ring[(wr & RING_MASK) * 2 + 1] = s[i * 2 + 1];
    }
    play_wr = wr;
    if(play_on)
        USBD_LL_PrepareReceive(pdev, UAC_OUT_EP, rx_buf, UAC_MAX_PACKET);
    return USBD_OK;
}

uint8_t uac_data_in(USBD_HandleTypeDef* pdev, uint8_t epnum)
{
    (void)pdev;
    if(epnum == (UAC_IN_EP & 0xFU))
    {
        in_busy = 0;
        if(rec_on)
            send_rec(pdev); /* queue the next frame's packet right away */
    }
    else if(epnum == (UAC_FB_EP & 0xFU))
    {
        fb_busy = 0;
        fb_seen = 1;
        dbg[2]++;
    }
    return USBD_OK;
}

uint8_t uac_iso_in_incomplete(USBD_HandleTypeDef* pdev, uint8_t epnum)
{
    uint8_t ep = epnum | 0x80U;
    dbg[3]++;
    if(ep == UAC_IN_EP || ep == UAC_FB_EP)
    {
        USBD_LL_FlushEP(pdev, ep);
        if(ep == UAC_IN_EP)
            in_busy = 0;
        else
        {
            fb_busy = 0;
            if(!fb_seen && fb_miss < 255)
                fb_miss++;
        }
    }
    return USBD_OK;
}

uint8_t uac_iso_out_incomplete(USBD_HandleTypeDef* pdev, uint8_t epnum)
{
    (void)epnum;
    if(play_on)
        rearm_out(pdev); /* frame parity is lost after a missed packet */
    return USBD_OK;
}

uint8_t uac_sof(USBD_HandleTypeDef* pdev)
{
    sof_n++;
    if(play_on)
    {
        if(sof_n - last_out_sof > 4U)
        {
            /* The host's packets stopped arriving (frame parity lost after a
             * missed frame): re-arm the endpoint. */
            last_out_sof = sof_n;
            rearm_out(pdev);
        }
        int32_t fill = (int32_t)(play_wr - play_rd);
        play_avg_x16 += (fill * 16 - play_avg_x16) / 32;
        if((sof_n % FB_PERIOD) == 0)
        {
            set_feedback(play_avg_x16);
            if(!fb_busy && (fb_seen || fb_miss < FB_GIVE_UP))
            {
                fb_busy = 1;
                if(USBD_LL_Transmit(pdev, UAC_FB_EP, fb_buf, 3) != USBD_OK)
                    fb_busy = 0;
            }
        }
    }
    if(rec_on)
    {
        int32_t fill = (int32_t)(rec_wr - rec_rd);
        rec_avg_x16 += (fill * 16 - rec_avg_x16) / 32;
        if(!in_busy)
            send_rec(pdev);
    }
    return USBD_OK;
}

int UsbAudio_PlaybackActive(void) { return play_on; }
int UsbAudio_RecordActive(void) { return rec_on; }

size_t UsbAudio_Read(float* l, float* r, size_t n)
{
    if(!play_on)
        return 0;
    uint32_t fill = play_wr - play_rd;
    if(!play_primed)
    {
        if(fill < PLAY_PRIME)
            return 0;
        play_primed = 1;
    }
    if(fill < n)
    {
        play_primed = 0; /* underrun: refill before resuming */
        return 0;
    }
    uint32_t rd = play_rd;
    for(size_t i = 0; i < n; i++, rd++)
    {
        l[i] = play_ring[(rd & RING_MASK) * 2] * (1.f / 32768.f);
        r[i] = play_ring[(rd & RING_MASK) * 2 + 1] * (1.f / 32768.f);
    }
    play_rd = rd;
    return n;
}

static int16_t to16(float x)
{
    x *= 32767.f;
    if(x > 32767.f)
        x = 32767.f;
    if(x < -32768.f)
        x = -32768.f;
    return (int16_t)x;
}

void UsbAudio_Write(const float* l, const float* r, size_t n)
{
    if(!rec_on)
        return;
    uint32_t wr    = rec_wr;
    uint32_t space = RING_FRAMES - (wr - rec_rd);
    if(n > space)
        n = space;
    for(size_t i = 0; i < n; i++, wr++)
    {
        rec_ring[(wr & RING_MASK) * 2]     = to16(l[i]);
        rec_ring[(wr & RING_MASK) * 2 + 1] = to16(r[i]);
    }
    rec_wr = wr;
}

/* Debug: one marker frame then eight counters, straight into the record ring. */
void UsbAudio_DebugWrite(void)
{
    if(!rec_on)
        return;
    dbg[6] = play_on | (play_primed << 2);
    dbg[7] = play_wr - play_rd;
    if(RING_FRAMES - (rec_wr - rec_rd) < 12)
        return;
    uint32_t wr = rec_wr;
    rec_ring[(wr & RING_MASK) * 2] = rec_ring[(wr & RING_MASK) * 2 + 1] = 32767;
    wr++;
    for(int i = 0; i < 8; i++, wr++)
        rec_ring[(wr & RING_MASK) * 2] = rec_ring[(wr & RING_MASK) * 2 + 1] = (int16_t)dbg[i];
    rec_wr = wr;
}
