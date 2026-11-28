/* usb_composite: see usb_composite.h. */
#include "usb_composite.h"

#include <stdatomic.h>
#include <string.h>

#include "cat_port.h"
#include "device/dcd.h"
#include "device/usbd_pvt.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "soc/usb_dwc_struct.h"
#include "tusb.h"
#include "usb_device_uac.h"

#include "usb_descriptors.h"

static const char *TAG = "usb";

static usb_composite_config_t s_cfg;
static volatile bool s_mounted;

/* ---- audio ---------------------------------------------------------------
 *
 * The audio component hands over raw bytes in buffers that are not
 * guaranteed to be aligned for int16_t, so samples go through a local
 * buffer rather than a pointer cast.
 */
#define CHUNK_SAMPLES 240

static esp_err_t audio_from_host_cb(uint8_t *buf, size_t len, void *ctx)
{
    (void)ctx;
    if (!s_cfg.audio_from_host) return ESP_OK;

    int16_t samples[CHUNK_SAMPLES];
    size_t total = len / sizeof(int16_t);
    for (size_t done = 0; done < total;) {
        size_t n = total - done;
        if (n > CHUNK_SAMPLES) n = CHUNK_SAMPLES;
        memcpy(samples, buf + done * sizeof(int16_t), n * sizeof(int16_t));
        s_cfg.audio_from_host(s_cfg.ctx, samples, n);
        done += n;
    }
    return ESP_OK;
}

/* The audio component's microphone task asks for a block every
 * CONFIG_UAC_MIC_INTERVAL_MS with vTaskDelayUntil, which does not wait at all
 * once the task is behind: it asks again at once until it has made up every
 * block it missed. If a block costs more than its interval, it never catches
 * up and holds core 1 for good. The host only ever gets the newest block, so
 * a block asked for ahead of time is silence, and one asked for more than an
 * interval late is dropped and the schedule starts again from now: an
 * overloaded board loses audio but keeps running.
 *
 * Each block the host got as silence for either reason is counted, so that a
 * hole in its audio can be laid to this or cleared of it.
 *
 * A stream starting is neither held to the schedule nor counted. The audio
 * component asks for a stream's first block the moment the host starts
 * recording, wherever in a tick that falls, and for the rest on its ticks,
 * and the first of those can run some milliseconds late behind the USB task.
 * A schedule begun from either would leave the blocks that follow, asked
 * for on time, looking early by up to half an interval, and one of them
 * would be answered with silence. So the first few blocks of a stream are
 * always made, and each starts the schedule afresh. A block ten intervals
 * late and more is taken for a stream starting: once behind, the task is
 * never left to fall that far. A host that stops recording and starts again
 * inside that time is not told from a block out of its time, and may still
 * count one. */
#define MIC_RESTART_INTERVALS 10
#define MIC_SETTLE_BLOCKS 4

static _Atomic uint32_t s_mic_late, s_mic_early;

static bool mic_block_due(size_t samples)
{
    static int64_t due;
    static unsigned settling; /* blocks still to be made before the schedule is held to */
    const int64_t interval = (int64_t)samples * 1000000 / CONFIG_UAC_SAMPLE_RATE;
    int64_t now = esp_timer_get_time();
    if (now > due + MIC_RESTART_INTERVALS * interval) settling = MIC_SETTLE_BLOCKS;
    if (settling) {
        settling--;
        due = now + interval;
        return true;
    }
    if (now + interval / 2 < due) { /* making up for lost time */
        atomic_fetch_add(&s_mic_early, 1u);
        return false;
    }
    if (now > due + interval) {
        atomic_fetch_add(&s_mic_late, 1u);
        due = now + interval;
        return false;
    }
    due += interval;
    return true;
}

void usb_composite_audio_status(usb_composite_audio_status_t *st)
{
    st->late = atomic_load(&s_mic_late);
    st->early = atomic_load(&s_mic_early);
}

static esp_err_t audio_to_host_cb(uint8_t *buf, size_t len, size_t *bytes_read, void *ctx)
{
    (void)ctx;
    size_t total = len / sizeof(int16_t);
    if (!s_cfg.audio_to_host || !mic_block_due(total)) {
        memset(buf, 0, total * sizeof(int16_t));
    } else {
        int16_t samples[CHUNK_SAMPLES];
        for (size_t done = 0; done < total;) {
            size_t n = total - done;
            if (n > CHUNK_SAMPLES) n = CHUNK_SAMPLES;
            s_cfg.audio_to_host(s_cfg.ctx, samples, n);
            memcpy(buf + done * sizeof(int16_t), samples, n * sizeof(int16_t));
            done += n;
        }
    }
    *bytes_read = total * sizeof(int16_t);
    return ESP_OK;
}

/* ---- serial ----------------------------------------------------------------
 *
 * Replies wait in cat_port, not in TinyUSB's buffer, and one packet's worth
 * goes out whenever the IN endpoint is free: from the writer's task when it
 * already is, and from the USB task when a transfer completes. Whatever
 * waits there can then be dropped when it goes stale or when the port is
 * opened afresh, which a byte already in TinyUSB's buffer cannot. s_send
 * keeps the two senders from sending out of order; neither waits for it.
 */
static cat_port_t s_port;
static portMUX_TYPE s_port_mux = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t s_send;
static volatile bool s_send_again;
static cat_port_watch_t s_watch;
static _Atomic bool s_send_deferred;

/* The core TinyUSB's interrupt runs on, and every task that arms a
 * transfer: see usb_composite_init(). */
#if CONFIG_UAC_TINYUSB_TASK_CORE >= 0
#define USB_CORE CONFIG_UAC_TINYUSB_TASK_CORE
#else
#define USB_CORE 1
#endif
#define CAT_IN_BIT (1u << (EPNUM_CDC_IN & 0x0F))
static portMUX_TYPE s_reg_mux = portMUX_INITIALIZER_UNLOCKED;

static void port_lock(void *ctx)
{
    (void)ctx;
    taskENTER_CRITICAL(&s_port_mux);
}

static void port_unlock(void *ctx)
{
    (void)ctx;
    taskEXIT_CRITICAL(&s_port_mux);
}

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

/* The CAT IN endpoint as TinyUSB and the hardware see it. The hardware
 * clears EPENA when a transfer completes, and XferSize counts down as the
 * interrupt writes its bytes into the FIFO. Plain register reads. */
static void cat_in_state(cat_port_in_t *in)
{
    const int n = (EPNUM_CDC_IN & 0x0F) - 1;
    in->busy = usbd_edpt_busy(0, EPNUM_CDC_IN);
    in->armed = USB_DWC.in_eps[n].diepctl_reg.epena;
    in->unsent = USB_DWC.in_eps[n].dieptsiz_reg.xfersize;
    in->fifo_irq = (USB_DWC.diepempmsk_reg.val & CAT_IN_BIT) != 0;
}

/* Send what waits, a packet's worth, if the endpoint is free; else only drop
 * what has gone stale. On USB_CORE only: arming a transfer from the other
 * core races the interrupt (see usb_composite_init). */
static void send_now(void)
{
    if (!s_send || xSemaphoreTake(s_send, 0) != pdTRUE) {
        s_send_again = true; /* the other sender goes round once more */
        return;
    }
    do {
        s_send_again = false;
        uint8_t buf[CAT_PORT_FRAME_MAX];
        bool free = s_mounted && !usbd_edpt_busy(0, EPNUM_CDC_IN) &&
                    tud_cdc_write_available() >= sizeof buf;
        size_t n = cat_port_take(&s_port, free ? buf : NULL, free ? sizeof buf : 0, now_ms());
        if (n) {
            tud_cdc_write(buf, (uint32_t)n);
            tud_cdc_write_flush();
        }
        xSemaphoreGive(s_send);
    } while (s_send_again && xSemaphoreTake(s_send, 0) == pdTRUE);
}

static void send_deferred(void *arg)
{
    (void)arg;
    atomic_store(&s_send_deferred, false);
    send_now();
}

/* From any task: at once on USB_CORE, else in the USB task. */
static void send_waiting(void)
{
    if (xPortGetCoreID() == USB_CORE) {
        send_now();
    } else if (!atomic_exchange(&s_send_deferred, true)) {
        usbd_defer_func(send_deferred, NULL, false);
    }
}

/* In the USB task, on USB_CORE, with the interrupt held off: the
 * read-modify-write cannot be undone by the interrupt's own. */
static void unmask_cat_in(void *arg)
{
    (void)arg;
    taskENTER_CRITICAL(&s_reg_mux);
    USB_DWC.diepempmsk_reg.val |= CAT_IN_BIT;
    taskEXIT_CRITICAL(&s_reg_mux);
}

void tud_cdc_rx_cb(uint8_t itf)
{
    uint8_t buf[CFG_TUD_CDC_EP_BUFSIZE];
    while (tud_cdc_n_available(itf)) {
        uint32_t n = tud_cdc_n_read(itf, buf, sizeof buf);
        if (n == 0) break;
        if (s_cfg.serial_rx) s_cfg.serial_rx(s_cfg.ctx, buf, n);
    }
}

/* In the USB task, as an IN transfer completes. */
void tud_cdc_tx_complete_cb(uint8_t itf)
{
    (void)itf;
    send_now();
}

void tud_cdc_line_state_cb(uint8_t itf, bool dtr, bool rts)
{
    (void)itf;
    if (s_cfg.line_state) s_cfg.line_state(s_cfg.ctx, dtr, rts);
}

size_t usb_composite_serial_write(const uint8_t *bytes, size_t len)
{
    if (!s_mounted || !cat_port_put(&s_port, bytes, len, now_ms())) return 0;
    send_waiting();
    return len;
}

void usb_composite_serial_discard(void)
{
    cat_port_discard(&s_port);
}

void usb_composite_serial_poll(void)
{
    if (!s_mounted) return;
    cat_port_in_t in;
    cat_in_state(&in);
    switch (cat_port_watch(&s_port, &s_watch, &in, now_ms())) {
    case CAT_PORT_IN_LOST:
        /* The stack still waits for a completion the hardware gave long
         * ago: it was lost on the way to the USB task. Hand it over, as the
         * interrupt would have; TinyUSB then frees the endpoint and sends
         * what waits. Nothing else is touched, so the data toggle stays
         * right. */
        ESP_LOGW(TAG, "CAT port: a lost IN completion, restored");
        dcd_event_xfer_complete(0, EPNUM_CDC_IN, 0, XFER_RESULT_SUCCESS, false);
        return;
    case CAT_PORT_IN_STARVED:
        /* Armed, but its bytes never went into the FIFO, and the interrupt
         * that would write them is masked: the host gets NAK for ever.
         * Unmask it, and the interrupt writes them and the transfer
         * completes as usual. */
        ESP_LOGW(TAG, "CAT port: an IN transfer starved of its FIFO interrupt (%u bytes unsent), unmasked",
                 (unsigned)in.unsent);
        usbd_defer_func(unmask_cat_in, NULL, false);
        return;
    case CAT_PORT_IN_OK:
        break;
    }
    if (cat_port_waiting(&s_port)) send_waiting();
}

void usb_composite_serial_status(usb_composite_serial_status_t *st)
{
    cat_port_status_t ps;
    cat_port_get_status(&s_port, &ps);
    st->stale = ps.stale;
    st->full = ps.full;
    st->discarded = ps.discarded;
    st->recovered = ps.recovered;
    st->rearmed = ps.rearmed;
    cat_port_in_t in;
    cat_in_state(&in);
    st->in_busy = in.busy;
    st->in_armed = in.armed;
    st->in_unsent = in.unsent;
    st->in_fifo_irq = in.fifo_irq;
}

/* ---- device state ---------------------------------------------------------- */

void tud_mount_cb(void)
{
    s_mounted = true;
    ESP_LOGI(TAG, "configured by host");
}

void tud_umount_cb(void)
{
    s_mounted = false;
    ESP_LOGI(TAG, "disconnected");
}

void tud_suspend_cb(bool remote_wakeup_en)
{
    (void)remote_wakeup_en;
    ESP_LOGI(TAG, "suspended");
}

void tud_resume_cb(void)
{
    ESP_LOGI(TAG, "resumed");
}

bool usb_composite_mounted(void)
{
    return s_mounted;
}

/* TinyUSB's DWC2 driver arms an IN transfer by setting the endpoint's bit
 * in DIEPEMPMSK, read-modify-write, in a critical section that holds off
 * interrupts only on its own core; the interrupt clears bits there with a
 * read-modify-write of its own and no lock. With the interrupt on one core
 * and a task arming a transfer on the other, one write can undo the other,
 * and a lost bit leaves that transfer armed with nothing ever written to
 * its FIFO: the CAT port's IN endpoint answered NAK for good, on the bench
 * on Nov 27, 2026, while audio kept the interrupt busy. esp_intr_alloc()
 * puts the interrupt on the core that starts TinyUSB, so it is started from
 * a task on USB_CORE, where the TinyUSB, audio and CAT tasks all run and
 * their critical sections hold the interrupt off. */
typedef struct {
    uac_device_config_t *uac;
    esp_err_t err;
    SemaphoreHandle_t done;
} start_t;

static void start_task(void *arg)
{
    start_t *st = arg;
    st->err = uac_device_init(st->uac);
    xSemaphoreGive(st->done);
    vTaskDelete(NULL);
}

esp_err_t usb_composite_init(const usb_composite_config_t *config)
{
    if (config) s_cfg = *config;
    cat_port_init(&s_port, port_lock, port_unlock, NULL);
    s_send = xSemaphoreCreateMutex();
    if (!s_send) return ESP_ERR_NO_MEM;

    /* The audio component brings up the PHY and TinyUSB and runs the USB
     * task; the CDC class rides along in the same stack. */
    uac_device_config_t uac = {
        .output_cb = audio_from_host_cb,
        .input_cb = audio_to_host_cb,
        .spk_itf_num = ITF_NUM_AUDIO_SPK,
        .mic_itf_num = ITF_NUM_AUDIO_MIC,
    };
    start_t st = {.uac = &uac, .err = ESP_FAIL, .done = xSemaphoreCreateBinary()};
    if (!st.done) return ESP_ERR_NO_MEM;
    if (xTaskCreatePinnedToCore(start_task, "usb_start", 4096, &st, 5, NULL, USB_CORE) != pdPASS) {
        vSemaphoreDelete(st.done);
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreTake(st.done, portMAX_DELAY);
    vSemaphoreDelete(st.done);
    if (st.err == ESP_OK) ESP_LOGI(TAG, "TinyUSB and its interrupt on core %d", USB_CORE);
    return st.err;
}
