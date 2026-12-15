/*
 * SPDX-FileCopyrightText: 2019-2026 SiFli Technologies(Nanjing) Co., Ltd
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <math.h>
#include <stddef.h>
#include <stdlib.h>

#include "rtthread.h"
#include "usbh_uac_stream.h"
#include "uac_tone.h"

#define SPK_FRAME_COUNT 4
#define SPK_SAMPLE_BYTES 2
#define SPK_LOG_INTERVAL_MS 1000
#define SPK_TONE_THREAD_STACK 2048
#define SPK_SINE_TABLE_BITS 8
#define SPK_SINE_TABLE_SIZE (1U << SPK_SINE_TABLE_BITS)

static USB_MEM_ALIGNX uint8_t g_speaker_buffers[SPK_FRAME_COUNT][AUDIO_SPEAKER_EP_MAX_MPS];
static struct usbh_audioframe g_speaker_frames[SPK_FRAME_COUNT];
static int16_t g_sine_table[SPK_SINE_TABLE_SIZE];
static struct rt_semaphore g_tone_wakeup;
static struct rt_mutex g_speaker_control;
static rt_thread_t g_tone_thread;
static bool g_tone_ready;
static volatile bool g_tone_running;
static volatile bool g_tone_stop_requested;
static uint32_t g_tone_rate;
static uint32_t g_tone_hz;
static uint32_t g_tone_duration_ms;
static volatile uint32_t g_tone_amp_pct;
static uint16_t g_speaker_mps;
static uint8_t g_speaker_channels;
static uint32_t g_speaker_sent;
static uint32_t g_speaker_underrun;
static int g_speaker_last_error;

bool uac_tone_is_running(void)
{
    return g_tone_running;
}

/* The binary stream library reads hport->bus directly at this offset. */
_Static_assert(offsetof(struct usbh_hubport, bus) == 0x364, "UAC stream library ABI mismatch");
extern volatile uint32_t audio_speaker_complete_count;

static bool uac_parse_uint(const char *text, uint32_t max, uint32_t *value)
{
    char *end;
    if (*text < '0' || *text > '9')
    {
        return false;
    }
    errno = 0;
    unsigned long parsed = strtoul(text, &end, 10);
    if (*end != '\0' || errno == ERANGE || parsed > max)
    {
        return false;
    }
    *value = parsed;
    return true;
}

static void uac_tone_stop(void)
{
    g_tone_stop_requested = true;
    while (g_tone_running)
    {
        rt_thread_mdelay(1);
    }
}

static struct usbh_audio *uac_get_audio(void)
{
    return (struct usbh_audio *)usbh_find_class_instance("/dev/audio0");
}

static struct usbh_audio_as_msg *uac_get_output_stream(struct usbh_audio *audio)
{
    for (uint8_t i = 0; i < audio->bInCollection && i < CONFIG_USBHOST_AUDIO_MAX_STREAMS; i++)
    {
        if (audio->as_msg_table[i].is_tx)
        {
            return &audio->as_msg_table[i];
        }
    }
    return RT_NULL;
}

static int16_t uac_tone_sample(uint32_t phase, uint32_t amplitude)
{
    uint32_t index = phase >> (32 - SPK_SINE_TABLE_BITS);
    uint32_t fraction = (phase >> (32 - SPK_SINE_TABLE_BITS - 8)) & 0xff;
    int32_t first = g_sine_table[index];
    int32_t second = g_sine_table[(index + 1) & (SPK_SINE_TABLE_SIZE - 1)];
    int32_t sample = first + ((second - first) * (int32_t)fraction) / 256;

    return (int16_t)((sample * (int32_t)amplitude) / 100);
}

static void uac_tone_thread_entry(void *parameter)
{
    (void)parameter;
    while (1)
    {
        rt_sem_take(&g_tone_wakeup, RT_WAITING_FOREVER);
        if (!g_tone_running)
        {
            continue;
        }

        uint32_t start_tick = rt_tick_get();
        uint32_t last_report_tick = start_tick;
        uint32_t last_report_sent = 0;
        uint32_t last_complete = 0;
        bool first_complete = false;
        uint32_t phase = 0;
        uint32_t phase_step = g_tone_hz == 0 ? 0 : (uint32_t)(((uint64_t)g_tone_hz << 32) / g_tone_rate);
        g_speaker_sent = 0;
        g_speaker_underrun = 0;
        g_speaker_last_error = 0;

        USB_LOG_INFO("[spk] producer started rate=%u tone=%uHz amp=%u%% duration=%ums\r\n",
                     g_tone_rate, g_tone_hz, g_tone_amp_pct, g_tone_duration_ms);
        while (g_tone_running && !g_tone_stop_requested)
        {
            if (g_tone_duration_ms != 0 && rt_tick_get() - start_tick >= rt_tick_from_millisecond(g_tone_duration_ms))
            {
                USB_LOG_INFO("[spk] duration elapsed\r\n");
                break;
            }

            uint32_t complete = audio_speaker_complete_count;
            uint32_t now = rt_tick_get();
            if (!first_complete && complete != 0)
            {
                first_complete = true;
                USB_LOG_INFO("[spk] first ISO OUT completion observed\r\n");
            }
            if (now - last_report_tick >= rt_tick_from_millisecond(SPK_LOG_INTERVAL_MS))
            {
                USB_LOG_INFO("[spk] complete=%u/s sent=%u/s total_sent=%u pool_waits=%u mps=%u\r\n",
                             complete - last_complete, g_speaker_sent - last_report_sent,
                             g_speaker_sent, g_speaker_underrun, g_speaker_mps);
                last_report_tick = now;
                last_report_sent = g_speaker_sent;
                last_complete = complete;
            }

            struct usbh_audioframe *frame = usbh_uac_speaker_frame_alloc();
            if (frame == NULL)
            {
                g_speaker_underrun++;
                rt_thread_mdelay(1);
                continue;
            }
            uint16_t mps = g_speaker_mps;
            uint32_t sample_count = mps / SPK_SAMPLE_BYTES;
            int16_t *samples = (int16_t *)frame->frame_buf;
            uint32_t amplitude = g_tone_amp_pct;
            for (uint32_t i = 0; i < sample_count; i += g_speaker_channels)
            {
                int16_t sample = g_tone_hz == 0 ? 0 : uac_tone_sample(phase, amplitude);
                for (uint8_t ch = 0; ch < g_speaker_channels; ch++)
                {
                    samples[i + ch] = sample;
                }
                phase += phase_step;
            }
            frame->frame_size = mps;

            int ret = usbh_uac_speaker_frame_send(frame);
            if (ret < 0)
            {
                g_speaker_last_error = ret;
                USB_LOG_ERR("[spk] frame send failed ret=%d size=%u mps=%u\r\n", ret, frame->frame_size, mps);
                break;
            }
            g_speaker_sent++;
            if (g_speaker_sent == 1)
            {
                USB_LOG_INFO("[spk] first PCM frame queued bytes=%u\r\n", mps);
            }
        }

        USB_LOG_INFO("[spk] stopping stream complete=%u sent=%u pool_waits=%u error=%d\r\n",
                     audio_speaker_complete_count, g_speaker_sent, g_speaker_underrun, g_speaker_last_error);
        rt_mutex_take(&g_speaker_control, RT_WAITING_FOREVER);
        usbh_audio_speaker_stream_stop();
        g_tone_stop_requested = false;
        USB_LOG_INFO("[spk] stream stopped\r\n");
        g_tone_running = false;
        rt_mutex_release(&g_speaker_control);
    }
}

int uac_tone_init(void)
{
    for (uint32_t i = 0; i < SPK_SINE_TABLE_SIZE; i++)
    {
        g_sine_table[i] = (int16_t)(sinf((float)i * 6.28318530718f / SPK_SINE_TABLE_SIZE) * 32767.0f);
    }
    for (uint32_t i = 0; i < SPK_FRAME_COUNT; i++)
    {
        g_speaker_frames[i].frame_buf = g_speaker_buffers[i];
        g_speaker_frames[i].frame_bufsize = sizeof(g_speaker_buffers[i]);
    }

    int ret = usbh_audio_speaker_stream_create(g_speaker_frames, SPK_FRAME_COUNT);
    USB_LOG_INFO("[spk] frame pool create ret=%d count=%u buffer=%u bytes\r\n",
                 ret, SPK_FRAME_COUNT, AUDIO_SPEAKER_EP_MAX_MPS);
    if (ret < 0)
    {
        return ret;
    }
    if (rt_sem_init(&g_tone_wakeup, "spk_wk", 0, RT_IPC_FLAG_FIFO) != RT_EOK)
    {
        USB_LOG_ERR("[spk] semaphore initialization failed\r\n");
        return -1;
    }
    ret = rt_mutex_init(&g_speaker_control, "spk_ctl", RT_IPC_FLAG_PRIO);
    if (ret != RT_EOK)
    {
        rt_sem_detach(&g_tone_wakeup);
        USB_LOG_ERR("[spk] control mutex initialization failed ret=%d\r\n", ret);
        return ret;
    }

    g_tone_thread = rt_thread_create("uac_spk", uac_tone_thread_entry, RT_NULL,
                                     SPK_TONE_THREAD_STACK, 5, 10);
    if (g_tone_thread == RT_NULL)
    {
        USB_LOG_ERR("[spk] thread creation failed stack=%u\r\n", SPK_TONE_THREAD_STACK);
        return -1;
    }
    ret = rt_thread_startup(g_tone_thread);
    if (ret != RT_EOK)
    {
        return ret;
    }
    g_tone_ready = true;
    USB_LOG_INFO("[spk] initialized sine_table=%u thread_stack=%u\r\n",
                 SPK_SINE_TABLE_SIZE, SPK_TONE_THREAD_STACK);
    return 0;
}

static int usbh_uac_info(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    struct usbh_audio *audio = uac_get_audio();
    if (audio == NULL)
    {
        USB_LOG_ERR("[uac] no audio class instance at /dev/audio0\r\n");
        return -1;
    }

    USB_LOG_INFO("[uac] dev=/dev/audio0 bcdADC=0x%04x streams=%u opened=%u isoout_mps=%u\r\n",
                 audio->bcdADC, audio->bInCollection, audio->is_opened, audio->isoout_mps);
    for (uint8_t i = 0; i < audio->bInCollection && i < CONFIG_USBHOST_AUDIO_MAX_STREAMS; i++)
    {
        struct usbh_audio_as_msg *stream = &audio->as_msg_table[i];
        struct usbh_interface *intf = &audio->hport->config.intf[stream->stream_intf];
        USB_LOG_INFO("[uac] stream=%u is_tx=%u intf=%u ch=%u altsettings=%u fu=%u ep_attr=0x%02x\r\n",
                     i, stream->is_tx, stream->stream_intf, stream->bNrChannels, intf->altsetting_num,
                     stream->feature_unit_id, stream->ep_attr);
        for (uint8_t alt = 1; alt < intf->altsetting_num; alt++)
        {
            const struct audio_cs_if_as_format_type_descriptor *format = &stream->as_format[alt];
            USB_LOG_INFO("[uac] alt=%u ch=%u bps=%u\r\n",
                         alt, format->bNrChannels, format->bBitResolution);
        }
    }
    return 0;
}
MSH_CMD_EXPORT(usbh_uac_info, list the enumerated USB audio device and streams);

static int usbh_uac_spk_start(int argc, char **argv)
{
    if (argc < 3 || argc > 5)
    {
        USB_LOG_ERR("usage: usbh_uac_spk_start <rate> <tone_hz> [duration_ms] [amp_pct]\r\n");
        return -1;
    }
    if (!g_tone_ready)
    {
        USB_LOG_ERR("[spk] initialization failed\r\n");
        return -1;
    }
    uint32_t rate;
    uint32_t tone_hz;
    uint32_t duration_ms = 0;
    uint32_t amp_pct = 50;
    if (!uac_parse_uint(argv[1], 0xffffff, &rate) || rate == 0 ||
            !uac_parse_uint(argv[2], (rate - 1) / 2, &tone_hz) ||
            (argc >= 4 && !uac_parse_uint(argv[3], INT32_MAX / RT_TICK_PER_SECOND, &duration_ms)) ||
            (argc >= 5 && !uac_parse_uint(argv[4], 100, &amp_pct)))
    {
        USB_LOG_ERR("[spk] invalid rate, tone, duration or amplitude\r\n");
        return -1;
    }

    if (g_tone_running)
    {
        USB_LOG_INFO("[spk] restarting active stream\r\n");
        uac_tone_stop();
    }

    struct usbh_audio *audio = uac_get_audio();
    USB_LOG_INFO("[spk] start requested rate=%u tone=%uHz duration=%ums amp=%u%%\r\n",
                 rate, tone_hz, duration_ms, amp_pct);
    if (audio == NULL)
    {
        USB_LOG_ERR("[spk] no audio class instance, plug a UAC device first\r\n");
        return -1;
    }
    struct usbh_audio_as_msg *output = uac_get_output_stream(audio);
    if (output == RT_NULL)
    {
        USB_LOG_ERR("[spk] device has no audio output stream\r\n");
        return -1;
    }
    if (audio->is_opened)
    {
        USB_LOG_ERR("[spk] audio device is busy, stop the microphone stream first\r\n");
        return -1;
    }

    const struct usbh_interface *intf = &audio->hport->config.intf[output->stream_intf];
    const struct audio_cs_if_as_format_type_descriptor *format = &output->as_format[1];
    if (intf->altsetting_num < 2 || format->bBitResolution != 16 ||
            format->bSubframeSize != SPK_SAMPLE_BYTES || format->bNrChannels == 0)
    {
        USB_LOG_ERR("[spk] output requires a 16-bit PCM alternate setting\r\n");
        return -1;
    }
    uint8_t channels = format->bNrChannels;
    const struct usb_endpoint_descriptor *ep = &intf->altsetting[1].ep[0].ep_desc;
    uint32_t packet_bytes = (rate / 1000) * channels * SPK_SAMPLE_BYTES;
    /* The stream library submits fixed-size packets at 1 ms intervals. */
    if (rate % 1000 != 0 || ep->bInterval != 1 || packet_bytes > AUDIO_SPEAKER_EP_MAX_MPS ||
            ep->wMaxPacketSize != packet_bytes)
    {
        USB_LOG_ERR("[spk] unsupported 1 ms packet geometry rate=%u ch=%u mps=%u interval=%u\r\n",
                    rate, channels, ep->wMaxPacketSize, ep->bInterval);
        return -1;
    }

    USB_LOG_INFO("[spk] opening speaker stream rate=%u bps=16\r\n", rate);
    int ret = usbh_audio_speaker_stream_start(rate);
    if (ret < 0)
    {
        if (audio == uac_get_audio() && audio->is_opened)
        {
            usbh_audio_speaker_stream_stop();
        }
        USB_LOG_ERR("[spk] speaker stream open failed ret=%d (check rate/16-bit altsetting)\r\n", ret);
        return ret;
    }
    audio = uac_get_audio();
    output = audio ? uac_get_output_stream(audio) : RT_NULL;
    if (audio == NULL || output == RT_NULL || audio->isoout_mps == 0 ||
            audio->isoout_mps > AUDIO_SPEAKER_EP_MAX_MPS || output->bNrChannels == 0 ||
            audio->isoout_mps % (output->bNrChannels * SPK_SAMPLE_BYTES) != 0)
    {
        USB_LOG_ERR("[spk] bad output endpoint: mps=%u ch=%u\r\n",
                    audio ? audio->isoout_mps : 0, output ? output->bNrChannels : 0);
        usbh_audio_speaker_stream_stop();
        return -1;
    }

    g_tone_rate = rate;
    g_tone_hz = tone_hz;
    g_tone_duration_ms = duration_ms;
    g_tone_amp_pct = amp_pct;
    g_speaker_mps = audio->isoout_mps;
    g_speaker_channels = channels;
    g_tone_stop_requested = false;
    g_tone_running = true;
    USB_LOG_INFO("[spk] stream open dev=/dev/audio0 ch=%u rate=%u mps=%u packet=1ms samples/packet=%u tone=%uHz amp=%u%%\r\n",
                 output->bNrChannels, rate, audio->isoout_mps,
                 audio->isoout_mps / (output->bNrChannels * SPK_SAMPLE_BYTES), tone_hz, amp_pct);
    rt_sem_release(&g_tone_wakeup);
    return 0;
}
MSH_CMD_EXPORT(usbh_uac_spk_start, start the USB audio speaker sine tone);

static int usbh_uac_spk_stop(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    if (!g_tone_running)
    {
        USB_LOG_INFO("[spk] stream is already stopped\r\n");
        return 0;
    }
    USB_LOG_INFO("[spk] stop requested\r\n");
    uac_tone_stop();
    return 0;
}
MSH_CMD_EXPORT(usbh_uac_spk_stop, stop the USB audio speaker stream);

static int usbh_uac_spk_vol(int argc, char **argv)
{
    if (argc != 2)
    {
        USB_LOG_ERR("usage: usbh_uac_spk_vol <0..100>\r\n");
        return -1;
    }
    uint32_t volume;
    if (!uac_parse_uint(argv[1], 100, &volume))
    {
        USB_LOG_ERR("[spk] invalid volume\r\n");
        return -1;
    }
    if (!g_tone_ready)
    {
        USB_LOG_ERR("[spk] initialization failed\r\n");
        return -1;
    }
    /* Stop and volume both prepare requests in the same EP0 setup buffer. */
    rt_mutex_take(&g_speaker_control, RT_WAITING_FOREVER);
    struct usbh_audio *audio = uac_get_audio();
    if (audio == NULL)
    {
        rt_mutex_release(&g_speaker_control);
        USB_LOG_ERR("[spk] no audio class instance\r\n");
        return -1;
    }
    const struct usbh_audio_as_msg *output = uac_get_output_stream(audio);
    if (output == RT_NULL)
    {
        rt_mutex_release(&g_speaker_control);
        USB_LOG_ERR("[spk] device has no audio output stream\r\n");
        return -1;
    }
    bool has_volume = false;
    for (uint8_t ch = 0; ch <= output->bNrChannels; ch++)
    {
        if (output->bmaControls[ch * output->bControlSize] & AUDIO_FU_CONTROL_VOLUME)
        {
            has_volume = true;
            break;
        }
    }
    USB_LOG_INFO("[spk] setting device volume=%u%%\r\n", volume);
    int mute_ret = usbh_audio_set_mute(audio, false, true);
    int volume_ret = has_volume ? usbh_audio_set_volume(audio, volume, true) : 0;
    if (mute_ret < 0 || volume_ret < 0)
    {
        USB_LOG_ERR("[spk] device volume control failed mute_ret=%d volume_ret=%d\r\n",
                    mute_ret, volume_ret);
    }
    if (!has_volume || mute_ret < 0 || volume_ret < 0)
    {
        g_tone_amp_pct = volume;
        USB_LOG_INFO("[spk] software amplitude=%u%% for active playback\r\n", volume);
    }
    rt_mutex_release(&g_speaker_control);
    return 0;
}
MSH_CMD_EXPORT(usbh_uac_spk_vol, set USB audio speaker volume);
