#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <gtk/gtk.h>
#include <jack/jack.h>
#include <libusb-1.0/libusb.h>

#define VENDOR_ID          0x1686
#define PRODUCT_ID         0xF02B
#define EP_AUDIO_OUT       0x01
#define EP_AUDIO_IN        0x82

#define NUM_PHYS_CHANNELS  32
#define FRAME_BYTES        (NUM_PHYS_CHANNELS * (int)sizeof(int32_t))
#define PACKET_SIZE        1024
#define NUM_TRANSFERS      128

#define JACK_IN_CHANNELS   18
#define JACK_OUT_CHANNELS  20
#define PERIOD_COUNT       3

static volatile int running = 0;
static volatile int stream_ready = 0;
static volatile int active_transfers = 0;
static volatile int usb_thread_force_exit = 0;
static volatile int sample_rate_needs_reinit = 0;
static volatile int jack_is_shutdown = 0;
static volatile int app_shutting_down = 0;

// Accessed only on the GTK main thread
static int worker_active = 0;
static int join_needed = 0;

static pthread_mutex_t reason_mutex = PTHREAD_MUTEX_INITIALIZER;
static char stop_reason_msg[128] = "";

static jack_client_t *jack_client = NULL;
static jack_port_t *input_ports[JACK_IN_CHANNELS];   // Capture ports
static jack_port_t *output_ports[JACK_OUT_CHANNELS]; // Playback ports
static libusb_device_handle *dev_handle = NULL;
static libusb_context *ctx = NULL;

static volatile uint32_t current_sample_rate = 96000;
static volatile jack_nframes_t current_buffer_size = 1024;
static int target_alt_setting = 2;
static int debug_mode = 1;
static pid_t spawned_jackd_pid = 0;
static pid_t spawned_a2j_pid = 0;

#define RING_BUFFER_SIZE (PACKET_SIZE * 32768)
#define RING_BUFFER_MASK (RING_BUFFER_SIZE - 1)

// Output ring buffer (JACK Playback -> USB OUT)
static unsigned char ring_buffer_out[RING_BUFFER_SIZE];
static volatile int ring_head_out = 0;
static volatile int ring_tail_out = 0;

// Input ring buffer (USB IN -> JACK Capture)
static unsigned char ring_buffer_in[RING_BUFFER_SIZE];
static volatile int ring_head_in = 0;
static volatile int ring_tail_in = 0;

// Frame alignment accumulator for USB bulk IN
static unsigned char in_rem_buf[FRAME_BYTES];
static int in_rem_len = 0;

// DSP state for concealment and drift interpolation
static float prev_in_sample[NUM_PHYS_CHANNELS];
static float prev_out_sample[JACK_OUT_CHANNELS];

static pthread_t audio_thread;
static pthread_t usb_event_thread;

// GUI widget references
static GtkWidget *btn_start;
static GtkWidget *btn_stop;
static GtkWidget *lbl_status;

typedef struct {
    char *message;
    gboolean start_sensitive;
    gboolean stop_sensitive;
} UIUpdateData;

static void set_stop_reason(const char *msg) {
    if (!msg) return;
    pthread_mutex_lock(&reason_mutex);
    if (stop_reason_msg[0] == '\0') {
        snprintf(stop_reason_msg, sizeof(stop_reason_msg), "%s", msg);
    }
    pthread_mutex_unlock(&reason_mutex);
}

static gboolean update_ui_idle(gpointer user_data) {
    UIUpdateData *data = (UIUpdateData *)user_data;
    if (data) {
        if (running && !app_shutting_down) {
            if (data->message && GTK_IS_LABEL(lbl_status)) {
                gtk_label_set_text(GTK_LABEL(lbl_status), data->message);
            }
            if (GTK_IS_WIDGET(btn_start)) {
                gtk_widget_set_sensitive(btn_start, data->start_sensitive);
            }
            if (GTK_IS_WIDGET(btn_stop)) {
                gtk_widget_set_sensitive(btn_stop, data->stop_sensitive);
            }
        }
        free(data->message);
        free(data);
    }
    return G_SOURCE_REMOVE;
}

static void post_ui_update(const char *msg, gboolean start_sens, gboolean stop_sens) {
    if (app_shutting_down) return;
    UIUpdateData *data = (UIUpdateData *)malloc(sizeof(UIUpdateData));
    if (data) {
        data->message = msg ? strdup(msg) : NULL;
        data->start_sensitive = start_sens;
        data->stop_sensitive = stop_sens;
        g_idle_add(update_ui_idle, data);
    }
}

static gboolean on_worker_finished_idle(gpointer user_data) {
    char *msg = (char *)user_data;
    if (join_needed) {
        pthread_join(audio_thread, NULL);
        join_needed = 0;
        worker_active = 0;
    }
    if (!app_shutting_down) {
        if (msg && GTK_IS_LABEL(lbl_status)) {
            gtk_label_set_text(GTK_LABEL(lbl_status), msg);
        }
        if (GTK_IS_WIDGET(btn_start)) {
            gtk_widget_set_sensitive(btn_start, TRUE);
        }
        if (GTK_IS_WIDGET(btn_stop)) {
            gtk_widget_set_sensitive(btn_stop, FALSE);
        }
    }
    free(msg);
    return G_SOURCE_REMOVE;
}

static inline int get_ring_avail_out(void) {
    __sync_synchronize();
    int h = ring_head_out;
    int t = ring_tail_out;
    return (h - t) & RING_BUFFER_MASK;
}

static inline int get_ring_avail_in(void) {
    __sync_synchronize();
    int h = ring_head_in;
    int t = ring_tail_in;
    return (h - t) & RING_BUFFER_MASK;
}

static inline void ring_write_in_aligned(const unsigned char *src, int len) {
    if (len <= 0) return;
    int avail = get_ring_avail_in();
    int free_bytes = (RING_BUFFER_SIZE - 1) - avail;
    if (free_bytes >= len) {
        int head = ring_head_in;
        int first_part = RING_BUFFER_SIZE - head;
        if (first_part >= len) {
            memcpy(&ring_buffer_in[head], src, (size_t)len);
        } else {
            memcpy(&ring_buffer_in[head], src, (size_t)first_part);
            memcpy(ring_buffer_in, src + first_part, (size_t)(len - first_part));
        }
        __sync_synchronize();
        ring_head_in = (head + len) & RING_BUFFER_MASK;
    } else if (debug_mode) {
        fprintf(stderr, "\033[1;35m[DEBUG IN]\033[0m Overrun (USB IN ring buffer overflow)\n");
    }
}

// Helper: Start a2jmidid
static void start_a2jmidid(void) {
    if (spawned_a2j_pid > 0) return;
    pid_t pid = fork();
    if (pid == 0) {
        int dev_null = open("/dev/null", O_WRONLY);
        if (dev_null >= 0) {
            dup2(dev_null, STDOUT_FILENO);
            dup2(dev_null, STDERR_FILENO);
            close(dev_null);
        }
        execlp("a2jmidid", "a2jmidid", "-e", NULL);
        _exit(1);
    } else if (pid > 0) {
        spawned_a2j_pid = pid;
        if (debug_mode) {
            printf("[INFO] Started a2jmidid (PID: %d)\n", spawned_a2j_pid);
        }
    }
}

// Helper: Stop a2jmidid
static void stop_a2jmidid(void) {
    pid_t pid = spawned_a2j_pid;
    if (pid > 0) {
        spawned_a2j_pid = 0;
        kill(pid, SIGTERM);
        waitpid(pid, NULL, 0);
        if (debug_mode) {
            printf("[INFO] Stopped a2jmidid (PID: %d)\n", pid);
        }
    }
}

// Helper: Stop auto-spawned jackd
static void stop_spawned_jackd(void) {
    pid_t pid = spawned_jackd_pid;
    if (pid > 0) {
        spawned_jackd_pid = 0;
        kill(pid, SIGTERM);
        waitpid(pid, NULL, 0);
        if (debug_mode) {
            printf("[INFO] Stopped spawned jackd (PID: %d)\n", pid);
        }
    }
}

static int xrun_callback(void *arg) {
    (void)arg;
    if (debug_mode) {
        fprintf(stderr, "\033[1;31m[DEBUG XRUN]\033[0m JACK XRUN occurred!\n");
    }
    return 0;
}

static int buffer_size_callback(jack_nframes_t nframes, void *arg) {
    (void)arg;
    current_buffer_size = nframes;
    if (debug_mode) {
        printf("[INFO] Buffer size changed dynamically via JACK/QjackCtl: %u frames\n", nframes);
    }
    if (running) {
        char status_msg[128];
        snprintf(status_msg, sizeof(status_msg), "Running: %u Hz / %u frames (Alt %d)",
                 current_sample_rate, current_buffer_size, target_alt_setting);
        post_ui_update(status_msg, FALSE, TRUE);
    }
    return 0;
}

static int sample_rate_callback(jack_nframes_t nframes, void *arg) {
    (void)arg;
    if (nframes != 96000 && debug_mode) {
        fprintf(stderr, "\033[1;33m[WARN]\033[0m Non-96kHz sample rate detected via JACK: %u Hz (96000 Hz required)\n", nframes);
    }
    if (current_sample_rate != nframes) {
        current_sample_rate = nframes;
        sample_rate_needs_reinit = 1;
        if (debug_mode) {
            printf("[INFO] Sample rate changed via JACK/QjackCtl: %u Hz\n", nframes);
        }
    }
    return 0;
}

static void jack_shutdown_callback(void *arg) {
    (void)arg;
    if (debug_mode) {
        printf("[WARN] JACK server shutdown detected\n");
    }
    jack_is_shutdown = 1;
    stream_ready = 0;
    set_stop_reason("JACK stopped (Waiting for reconnection)");
    running = 0;
    if (ctx) {
        libusb_interrupt_event_handler(ctx);
    }
}

static void LIBUSB_CALL cb_out(struct libusb_transfer *transfer) {
    if (!running || !stream_ready || transfer->status == LIBUSB_TRANSFER_CANCELLED) {
        __sync_fetch_and_sub(&active_transfers, 1);
        return;
    }

    if (transfer->status == LIBUSB_TRANSFER_NO_DEVICE ||
        transfer->status == LIBUSB_TRANSFER_ERROR) {
        set_stop_reason("Error: USB device disconnected");
        running = 0;
        __sync_fetch_and_sub(&active_transfers, 1);
        return;
    }

    if (transfer->status == LIBUSB_TRANSFER_STALL) {
        if (debug_mode) {
            fprintf(stderr, "\033[1;33m[DEBUG USB]\033[0m OUT endpoint STALL\n");
        }
        if (libusb_clear_halt(dev_handle, EP_AUDIO_OUT) == LIBUSB_ERROR_NO_DEVICE) {
            set_stop_reason("Error: USB device disconnected");
            running = 0;
            __sync_fetch_and_sub(&active_transfers, 1);
            return;
        }
    } else if (transfer->status == LIBUSB_TRANSFER_COMPLETED) {
        int avail = get_ring_avail_out();
        if (avail >= PACKET_SIZE) {
            int tail = ring_tail_out;
            int first_part = RING_BUFFER_SIZE - tail;
            if (first_part >= PACKET_SIZE) {
                memcpy(transfer->buffer, &ring_buffer_out[tail], PACKET_SIZE);
            } else {
                memcpy(transfer->buffer, &ring_buffer_out[tail], (size_t)first_part);
                memcpy(transfer->buffer + first_part, ring_buffer_out, (size_t)(PACKET_SIZE - first_part));
            }
            __sync_synchronize();
            ring_tail_out = (tail + PACKET_SIZE) & RING_BUFFER_MASK;
        } else {
            if (debug_mode) {
                fprintf(stderr, "\033[1;35m[DEBUG OUT]\033[0m Underrun (USB OUT buffer starved: %d bytes left)\n", avail);
            }
            memset(transfer->buffer, 0, PACKET_SIZE);
        }
    }

    if (running && stream_ready) {
        if (libusb_submit_transfer(transfer) != 0) {
            __sync_fetch_and_sub(&active_transfers, 1);
        }
    } else {
        __sync_fetch_and_sub(&active_transfers, 1);
    }
}

static void LIBUSB_CALL cb_in(struct libusb_transfer *transfer) {
    if (!running || transfer->status == LIBUSB_TRANSFER_CANCELLED) {
        __sync_fetch_and_sub(&active_transfers, 1);
        return;
    }

    if (transfer->status == LIBUSB_TRANSFER_NO_DEVICE ||
        transfer->status == LIBUSB_TRANSFER_ERROR) {
        set_stop_reason("Error: USB device disconnected");
        running = 0;
        __sync_fetch_and_sub(&active_transfers, 1);
        return;
    }

    if (transfer->status == LIBUSB_TRANSFER_STALL) {
        if (debug_mode) {
            fprintf(stderr, "\033[1;33m[DEBUG USB]\033[0m IN endpoint STALL\n");
        }
        if (libusb_clear_halt(dev_handle, EP_AUDIO_IN) == LIBUSB_ERROR_NO_DEVICE) {
            set_stop_reason("Error: USB device disconnected");
            running = 0;
            __sync_fetch_and_sub(&active_transfers, 1);
            return;
        }
    } else if (transfer->status == LIBUSB_TRANSFER_COMPLETED) {
        int actual = transfer->actual_length;
        if (actual > 0) {
            if (in_rem_len == 0 && (actual & (FRAME_BYTES - 1)) == 0) {
                ring_write_in_aligned(transfer->buffer, actual);
            } else {
                const unsigned char *src = transfer->buffer;
                int left = actual;

                if (in_rem_len > 0) {
                    int need = FRAME_BYTES - in_rem_len;
                    if (left < need) {
                        memcpy(&in_rem_buf[in_rem_len], src, (size_t)left);
                        in_rem_len += left;
                        left = 0;
                    } else {
                        memcpy(&in_rem_buf[in_rem_len], src, (size_t)need);
                        src += need;
                        left -= need;
                        in_rem_len = 0;
                        ring_write_in_aligned(in_rem_buf, FRAME_BYTES);
                    }
                }

                int aligned = left & ~(FRAME_BYTES - 1);
                if (aligned > 0) {
                    ring_write_in_aligned(src, aligned);
                    src += aligned;
                    left -= aligned;
                }

                if (left > 0) {
                    memcpy(in_rem_buf, src, (size_t)left);
                    in_rem_len = left;
                }
            }
        }
    }

    if (running) {
        if (libusb_submit_transfer(transfer) != 0) {
            __sync_fetch_and_sub(&active_transfers, 1);
        }
    } else {
        __sync_fetch_and_sub(&active_transfers, 1);
    }
}

static void *usb_event_worker_thread(void *arg) {
    (void)arg;
    struct sched_param param;
    param.sched_priority = 80;
    pthread_setschedparam(pthread_self(), SCHED_FIFO, &param);

    while ((running || active_transfers > 0) && !usb_thread_force_exit) {
        struct timeval tv = {0, 2000};
        libusb_handle_events_timeout_completed(ctx, &tv, NULL);
    }
    return NULL;
}

static inline void pop_in_frame(float out_float[NUM_PHYS_CHANNELS], int *tail_in_ptr, int *in_avail_ptr) {
    int32_t frame_samples[NUM_PHYS_CHANNELS];
    int tail = *tail_in_ptr;
    int first_part = RING_BUFFER_SIZE - tail;
    const float inv_scale = 1.0f / 2147483648.0f;

    if (first_part >= FRAME_BYTES) {
        memcpy(frame_samples, &ring_buffer_in[tail], FRAME_BYTES);
    } else {
        memcpy(frame_samples, &ring_buffer_in[tail], (size_t)first_part);
        memcpy(((uint8_t *)frame_samples) + first_part, ring_buffer_in, (size_t)(FRAME_BYTES - first_part));
    }

    *tail_in_ptr = (tail + FRAME_BYTES) & RING_BUFFER_MASK;
    *in_avail_ptr -= FRAME_BYTES;

    for (int ch = 0; ch < NUM_PHYS_CHANNELS; ch++) {
        out_float[ch] = (float)frame_samples[ch] * inv_scale;
    }
}

static inline int32_t float_to_s32_safe(float sample) {
    if (!(sample >= -1.0f)) {
        sample = (sample < -1.0f) ? -1.0f : 0.0f; // Guard NaN -> 0.0f, -Inf -> -1.0f
    } else if (sample > 1.0f) {
        sample = 1.0f;
    }
    return (int32_t)((double)sample * 2147483647.0);
}

static inline void push_out_frame(const float in_20ch[JACK_OUT_CHANNELS], int *head_out_ptr) {
    int32_t samples_32ch[NUM_PHYS_CHANNELS];
    memset(samples_32ch, 0, sizeof(samples_32ch));

    for (int ch = 0; ch < JACK_OUT_CHANNELS; ch++) {
        samples_32ch[ch] = float_to_s32_safe(in_20ch[ch]);
    }

    int head = *head_out_ptr;
    int first_part = RING_BUFFER_SIZE - head;
    if (first_part >= FRAME_BYTES) {
        memcpy(&ring_buffer_out[head], samples_32ch, FRAME_BYTES);
    } else {
        memcpy(&ring_buffer_out[head], samples_32ch, (size_t)first_part);
        memcpy(ring_buffer_out, ((uint8_t *)samples_32ch) + first_part, (size_t)(FRAME_BYTES - first_part));
    }
    *head_out_ptr = (head + FRAME_BYTES) & RING_BUFFER_MASK;
}

int process_callback(jack_nframes_t nframes, void *arg) {
    (void)arg;

    jack_default_audio_sample_t *rec_bufs[JACK_IN_CHANNELS];
    for (int i = 0; i < JACK_IN_CHANNELS; i++) {
        rec_bufs[i] = input_ports[i]
            ? (jack_default_audio_sample_t *)jack_port_get_buffer(input_ports[i], nframes)
            : NULL;
    }

    if (!running || !stream_ready || nframes == 0) {
        for (int i = 0; i < JACK_IN_CHANNELS; i++) {
            if (rec_bufs[i]) {
                memset(rec_bufs[i], 0, nframes * sizeof(jack_default_audio_sample_t));
            }
        }
        return 0;
    }

    jack_default_audio_sample_t *play_bufs[JACK_OUT_CHANNELS];
    for (int i = 0; i < JACK_OUT_CHANNELS; i++) {
        play_bufs[i] = output_ports[i]
            ? (jack_default_audio_sample_t *)jack_port_get_buffer(output_ports[i], nframes)
            : NULL;
    }

    int period_bytes = (int)nframes * FRAME_BYTES;
    int base_cushion = period_bytes * (PERIOD_COUNT - 1);
    int min_cushion = PACKET_SIZE * 24;
    int cushion = (base_cushion > min_cushion) ? base_cushion : min_cushion;
    int drift_margin = period_bytes + (PACKET_SIZE * 8);

    // --- Input Processing (UAC-8 USB -> JACK Capture) ---
    int in_avail = get_ring_avail_in();
    int tail_in = ring_tail_in;
    int target_in_level = cushion + period_bytes;
    jack_nframes_t s_start = 0;

    if (in_avail > target_in_level + drift_margin && in_avail >= period_bytes + FRAME_BYTES) {
        // UAC-8 clock slightly faster: blend 2 frames into 1 at frame 0
        float dropped[NUM_PHYS_CHANNELS];
        float cur[NUM_PHYS_CHANNELS];
        pop_in_frame(dropped, &tail_in, &in_avail);
        pop_in_frame(cur, &tail_in, &in_avail);
        for (int ch = 0; ch < NUM_PHYS_CHANNELS; ch++) {
            float blended = 0.5f * (dropped[ch] + cur[ch]);
            prev_in_sample[ch] = cur[ch];
            if (ch < JACK_IN_CHANNELS && rec_bufs[ch]) {
                rec_bufs[ch][0] = blended;
            }
        }
        s_start = 1;
    } else if (in_avail < target_in_level - drift_margin && in_avail >= FRAME_BYTES && nframes >= 2) {
        // UAC-8 clock slightly slower: insert 1 interpolated frame before frame 0
        float cur[NUM_PHYS_CHANNELS];
        pop_in_frame(cur, &tail_in, &in_avail);
        for (int ch = 0; ch < NUM_PHYS_CHANNELS; ch++) {
            float interp = 0.5f * (prev_in_sample[ch] + cur[ch]);
            prev_in_sample[ch] = cur[ch];
            if (ch < JACK_IN_CHANNELS && rec_bufs[ch]) {
                rec_bufs[ch][0] = interp;
                rec_bufs[ch][1] = cur[ch];
            }
        }
        s_start = 2;
    }

    for (jack_nframes_t s = s_start; s < nframes; s++) {
        if (in_avail >= FRAME_BYTES) {
            float cur[NUM_PHYS_CHANNELS];
            pop_in_frame(cur, &tail_in, &in_avail);
            for (int ch = 0; ch < NUM_PHYS_CHANNELS; ch++) {
                prev_in_sample[ch] = cur[ch];
                if (ch < JACK_IN_CHANNELS && rec_bufs[ch]) {
                    rec_bufs[ch][s] = cur[ch];
                }
            }
        } else {
            for (int ch = 0; ch < NUM_PHYS_CHANNELS; ch++) {
                prev_in_sample[ch] *= 0.98f;
                if (ch < JACK_IN_CHANNELS && rec_bufs[ch]) {
                    rec_bufs[ch][s] = prev_in_sample[ch];
                }
            }
        }
    }

    __sync_synchronize();
    ring_tail_in = tail_in;

    // --- Output Processing (JACK Playback -> UAC-8 USB) ---
    int out_avail = get_ring_avail_out();
    int free_out_bytes = (RING_BUFFER_SIZE - 1) - out_avail;
    int target_out_level = cushion;
    int head_out = ring_head_out;

    if (out_avail > target_out_level + drift_margin && nframes >= 2) {
        // JACK clock slightly faster: blend frame 0 and frame 1 to prevent latency buildup
        int needed = ((int)nframes - 1) * FRAME_BYTES;
        if (free_out_bytes >= needed) {
            float frame_buf[JACK_OUT_CHANNELS];
            for (int ch = 0; ch < JACK_OUT_CHANNELS; ch++) {
                float s0 = play_bufs[ch] ? play_bufs[ch][0] : 0.0f;
                float s1 = play_bufs[ch] ? play_bufs[ch][1] : 0.0f;
                frame_buf[ch] = 0.5f * (s0 + s1);
            }
            push_out_frame(frame_buf, &head_out);

            for (jack_nframes_t s = 2; s < nframes; s++) {
                for (int ch = 0; ch < JACK_OUT_CHANNELS; ch++) {
                    frame_buf[ch] = play_bufs[ch] ? play_bufs[ch][s] : 0.0f;
                }
                push_out_frame(frame_buf, &head_out);
            }
            for (int ch = 0; ch < JACK_OUT_CHANNELS; ch++) {
                prev_out_sample[ch] = play_bufs[ch] ? play_bufs[ch][nframes - 1] : 0.0f;
            }
            __sync_synchronize();
            ring_head_out = head_out;
        }
    } else if (out_avail < target_out_level - drift_margin &&
               free_out_bytes >= ((int)nframes + 1) * FRAME_BYTES) {
        // JACK clock slightly slower: insert 1 interpolated frame to prevent USB OUT underrun
        float frame_buf[JACK_OUT_CHANNELS];
        for (int ch = 0; ch < JACK_OUT_CHANNELS; ch++) {
            float s0 = play_bufs[ch] ? play_bufs[ch][0] : 0.0f;
            frame_buf[ch] = 0.5f * (prev_out_sample[ch] + s0);
        }
        push_out_frame(frame_buf, &head_out);

        for (jack_nframes_t s = 0; s < nframes; s++) {
            for (int ch = 0; ch < JACK_OUT_CHANNELS; ch++) {
                frame_buf[ch] = play_bufs[ch] ? play_bufs[ch][s] : 0.0f;
            }
            push_out_frame(frame_buf, &head_out);
        }
        for (int ch = 0; ch < JACK_OUT_CHANNELS; ch++) {
            prev_out_sample[ch] = play_bufs[ch] ? play_bufs[ch][nframes - 1] : 0.0f;
        }
        __sync_synchronize();
        ring_head_out = head_out;
    } else if (free_out_bytes >= period_bytes) {
        float frame_buf[JACK_OUT_CHANNELS];
        for (jack_nframes_t s = 0; s < nframes; s++) {
            for (int ch = 0; ch < JACK_OUT_CHANNELS; ch++) {
                frame_buf[ch] = play_bufs[ch] ? play_bufs[ch][s] : 0.0f;
            }
            push_out_frame(frame_buf, &head_out);
        }
        for (int ch = 0; ch < JACK_OUT_CHANNELS; ch++) {
            prev_out_sample[ch] = play_bufs[ch] ? play_bufs[ch][nframes - 1] : 0.0f;
        }
        __sync_synchronize();
        ring_head_out = head_out;
    }

    return 0;
}

static int start_jackd_auto(void) {
    if (debug_mode) {
        printf("[INFO] JACK server not found. Spawning fallback jackd at 96000 Hz...\n");
    }
    pid_t pid = fork();
    if (pid == 0) {
        int dev_null = open("/dev/null", O_WRONLY);
        if (dev_null >= 0) {
            dup2(dev_null, STDOUT_FILENO);
            dup2(dev_null, STDERR_FILENO);
            close(dev_null);
        }
        execlp("jackd", "jackd", "-R", "-d", "dummy", "-r", "96000", "-p", "1024", NULL);
        _exit(1);
    } else if (pid > 0) {
        spawned_jackd_pid = pid;
        sleep(1);
        int wstatus = 0;
        if (waitpid(pid, &wstatus, WNOHANG) == pid) {
            spawned_jackd_pid = 0;
            return -1;
        }
        return 0;
    }
    return -1;
}

static int configure_uac8_hardware(int iface_claimed[3]) {
    if (!dev_handle) return -1;

    libusb_set_auto_detach_kernel_driver(dev_handle, 1);

    // Interface 0: Control, 1: Audio OUT, 2: Audio IN (3: MIDI left for ALSA)
    for (int iface = 0; iface <= 2; iface++) {
        if (!iface_claimed[iface]) {
            if (libusb_kernel_driver_active(dev_handle, iface) == 1) {
                libusb_detach_kernel_driver(dev_handle, iface);
            }
            int r = libusb_claim_interface(dev_handle, iface);
            if (r < 0) {
                if (debug_mode) {
                    fprintf(stderr, "\033[1;31m[ERROR]\033[0m Failed to claim interface %d: %s\n",
                            iface, libusb_error_name(r));
                }
                return r;
            }
            iface_claimed[iface] = 1;
        }
    }

    libusb_set_interface_alt_setting(dev_handle, 1, 0);
    libusb_set_interface_alt_setting(dev_handle, 2, 0);
    usleep(20000);

    unsigned char clk_sel = 1;
    libusb_control_transfer(dev_handle, 0x21, 0x01, 0x0100, 0x2900, &clk_sel, 1, 1000);

    unsigned char rate_data[4];
    rate_data[0] = (unsigned char)((current_sample_rate >> 0) & 0xFF);
    rate_data[1] = (unsigned char)((current_sample_rate >> 8) & 0xFF);
    rate_data[2] = (unsigned char)((current_sample_rate >> 16) & 0xFF);
    rate_data[3] = (unsigned char)((current_sample_rate >> 24) & 0xFF);
    libusb_control_transfer(dev_handle, 0x21, 0x01, 0x0100, 0x2500, rate_data, 4, 1000);
    libusb_control_transfer(dev_handle, 0x21, 0x01, 0x0100, 0x2800, rate_data, 4, 1000);

    unsigned char unmute_val[2] = {0x00, 0x00};
    libusb_control_transfer(dev_handle, 0x21, 0x01, 0x0100, 0x2900, unmute_val, 2, 1000);
    libusb_control_transfer(dev_handle, 0x21, 0x01, 0x0200, 0x2900, unmute_val, 2, 1000);

    unsigned char vol_val[2] = {0x00, 0x00};
    libusb_control_transfer(dev_handle, 0x21, 0x01, 0x0201, 0x2900, vol_val, 2, 1000);
    libusb_control_transfer(dev_handle, 0x21, 0x01, 0x0202, 0x2900, vol_val, 2, 1000);

    libusb_control_transfer(dev_handle, 0x01, 0x0B, (uint16_t)target_alt_setting, 0x0001, NULL, 0, 1000);
    libusb_control_transfer(dev_handle, 0x01, 0x0B, (uint16_t)target_alt_setting, 0x0002, NULL, 0, 1000);
    libusb_control_transfer(dev_handle, 0x02, 0x01, 0x0000, 0x0001, NULL, 0, 1000);
    libusb_control_transfer(dev_handle, 0x02, 0x01, 0x0000, 0x0082, NULL, 0, 1000);
    libusb_control_transfer(dev_handle, 0x01, 0x0B, (uint16_t)target_alt_setting, 0x0001, NULL, 0, 1000);
    libusb_control_transfer(dev_handle, 0x01, 0x0B, (uint16_t)target_alt_setting, 0x0002, NULL, 0, 1000);

    if (libusb_set_interface_alt_setting(dev_handle, 1, target_alt_setting) < 0 ||
        libusb_set_interface_alt_setting(dev_handle, 2, target_alt_setting) < 0) {
        return -1;
    }

    return 0;
}

static int submit_transfer_batch(struct libusb_transfer **transfers, int count) {
    int submitted = 0;
    for (int i = 0; i < count; i++) {
        if (!transfers[i]) continue;
        __sync_fetch_and_add(&active_transfers, 1);
        if (libusb_submit_transfer(transfers[i]) == 0) {
            submitted++;
        } else {
            __sync_fetch_and_sub(&active_transfers, 1);
        }
    }
    return submitted;
}

static void cancel_and_wait_transfers(struct libusb_transfer **in_transfers,
                                      struct libusb_transfer **out_transfers) {
    for (int i = 0; i < NUM_TRANSFERS; i++) {
        if (out_transfers[i]) libusb_cancel_transfer(out_transfers[i]);
        if (in_transfers[i])  libusb_cancel_transfer(in_transfers[i]);
    }
    if (ctx) {
        libusb_interrupt_event_handler(ctx);
    }
    int safety_timeout = 200;
    while (active_transfers > 0 && safety_timeout-- > 0) {
        usleep(10000);
    }
}

static void prepare_ring_buffers_and_prefill(void) {
    int period_bytes = (int)current_buffer_size * FRAME_BYTES;
    int base_cushion = period_bytes * (PERIOD_COUNT - 1);
    int min_cushion = PACKET_SIZE * 24;
    int cushion = (base_cushion > min_cushion) ? base_cushion : min_cushion;

    int wait_cycles = 0;
    while (get_ring_avail_in() < cushion && running && wait_cycles++ < 500) {
        usleep(1000);
    }

    int out_prefill = cushion + period_bytes;
    if (out_prefill >= RING_BUFFER_SIZE) {
        out_prefill = RING_BUFFER_SIZE / 2;
    }
    memset(ring_buffer_out, 0, (size_t)out_prefill);
    ring_tail_out = 0;
    __sync_synchronize();
    ring_head_out = out_prefill;
}

static void *audio_worker_thread(void *arg) {
    (void)arg;
    int r;
    jack_status_t status;
    char status_msg[128];
    int iface_claimed[3] = {0, 0, 0};
    int usb_thread_started = 0;
    struct libusb_transfer *out_transfers[NUM_TRANSFERS] = {0};
    struct libusb_transfer *in_transfers[NUM_TRANSFERS] = {0};
    unsigned char *out_buffers[NUM_TRANSFERS] = {0};
    unsigned char *in_buffers[NUM_TRANSFERS] = {0};

    stream_ready = 0;
    jack_is_shutdown = 0;
    sample_rate_needs_reinit = 0;
    active_transfers = 0;
    usb_thread_force_exit = 0;
    in_rem_len = 0;
    memset(prev_in_sample, 0, sizeof(prev_in_sample));
    memset(prev_out_sample, 0, sizeof(prev_out_sample));
    memset(input_ports, 0, sizeof(input_ports));
    memset(output_ports, 0, sizeof(output_ports));

    ring_head_in = 0;
    ring_tail_in = 0;
    ring_head_out = 0;
    ring_tail_out = 0;

    // 1. Connect to JACK server
    jack_client = jack_client_open("uac8_jack", JackNoStartServer, &status);
    if (!jack_client && running) {
        if (start_jackd_auto() == 0 && running) {
            jack_client = jack_client_open("uac8_jack", JackNoStartServer, &status);
        }
    }
    if (!jack_client) {
        set_stop_reason("Error: Failed to connect to JACK");
        running = 0;
        goto cleanup;
    }
    if (!running) goto cleanup;

    current_sample_rate = jack_get_sample_rate(jack_client);
    current_buffer_size = jack_get_buffer_size(jack_client);

    if (current_sample_rate != 96000) {
        if (debug_mode) {
            fprintf(stderr, "\033[1;31m[ERROR]\033[0m JACK is running at %u Hz, but 96000 Hz is required!\n",
                    current_sample_rate);
        }
        char err_msg[128];
        snprintf(err_msg, sizeof(err_msg), "Error: JACK is %u Hz (96000 Hz required)", current_sample_rate);
        set_stop_reason(err_msg);
        running = 0;
        goto cleanup;
    }

    target_alt_setting = 2;

    if (debug_mode) {
        printf("[INFO] Connected to JACK: %u Hz / Buffer: %u frames (Alt Setting: %d)\n",
               current_sample_rate, current_buffer_size, target_alt_setting);
    }

    jack_on_shutdown(jack_client, jack_shutdown_callback, NULL);
    jack_set_buffer_size_callback(jack_client, buffer_size_callback, NULL);
    jack_set_sample_rate_callback(jack_client, sample_rate_callback, NULL);
    jack_set_xrun_callback(jack_client, xrun_callback, NULL);
    jack_set_process_callback(jack_client, process_callback, NULL);

    for (int i = 0; i < JACK_IN_CHANNELS; i++) {
        char port_name[32];
        snprintf(port_name, sizeof(port_name), "capture_%d", i + 1);
        input_ports[i] = jack_port_register(jack_client, port_name,
                                            JACK_DEFAULT_AUDIO_TYPE, JackPortIsOutput, 0);
        if (!input_ports[i]) {
            set_stop_reason("Error: Failed to register JACK capture ports");
            running = 0;
            goto cleanup;
        }
    }

    for (int i = 0; i < JACK_OUT_CHANNELS; i++) {
        char port_name[32];
        snprintf(port_name, sizeof(port_name), "playback_%d", i + 1);
        output_ports[i] = jack_port_register(jack_client, port_name,
                                             JACK_DEFAULT_AUDIO_TYPE, JackPortIsInput, 0);
        if (!output_ports[i]) {
            set_stop_reason("Error: Failed to register JACK playback ports");
            running = 0;
            goto cleanup;
        }
    }

    // 2. Initialize USB via libusb
    r = libusb_init(&ctx);
    if (r < 0) {
        set_stop_reason("Error: libusb_init failed");
        running = 0;
        goto cleanup;
    }

    dev_handle = libusb_open_device_with_vid_pid(ctx, VENDOR_ID, PRODUCT_ID);
    if (!dev_handle) {
        set_stop_reason("Error: ZOOM UAC-8 not found");
        running = 0;
        goto cleanup;
    }

    if (configure_uac8_hardware(iface_claimed) < 0) {
        set_stop_reason("Error: Failed to claim/configure UAC-8 USB interface");
        running = 0;
        goto cleanup;
    }

    // 3. Allocate bulk transfers
    for (int i = 0; i < NUM_TRANSFERS; i++) {
        in_buffers[i] = (unsigned char *)calloc(1, PACKET_SIZE);
        in_transfers[i] = libusb_alloc_transfer(0);
        out_buffers[i] = (unsigned char *)calloc(1, PACKET_SIZE);
        out_transfers[i] = libusb_alloc_transfer(0);
        if (!in_buffers[i] || !in_transfers[i] || !out_buffers[i] || !out_transfers[i]) {
            set_stop_reason("Error: Out of memory allocating USB transfers");
            running = 0;
            goto cleanup;
        }
        libusb_fill_bulk_transfer(in_transfers[i], dev_handle, EP_AUDIO_IN,
                                  in_buffers[i], PACKET_SIZE, cb_in, NULL, 0);
        libusb_fill_bulk_transfer(out_transfers[i], dev_handle, EP_AUDIO_OUT,
                                  out_buffers[i], PACKET_SIZE, cb_out, NULL, 0);
    }

    // Submit IN transfers first so prefill runs without OUT underrun spam or ring races
    if (submit_transfer_batch(in_transfers, NUM_TRANSFERS) == 0) {
        set_stop_reason("Error: Failed to submit USB IN transfers");
        running = 0;
        goto cleanup;
    }

    if (pthread_create(&usb_event_thread, NULL, usb_event_worker_thread, NULL) != 0) {
        set_stop_reason("Error: Failed to create USB event thread");
        running = 0;
        goto cleanup;
    }
    usb_thread_started = 1;

    prepare_ring_buffers_and_prefill();
    if (!running) goto cleanup;

    if (jack_activate(jack_client) != 0) {
        set_stop_reason("Error: Failed to activate JACK client");
        running = 0;
        goto cleanup;
    }

    stream_ready = 1;
    __sync_synchronize();

    if (submit_transfer_batch(out_transfers, NUM_TRANSFERS) == 0) {
        set_stop_reason("Error: Failed to submit USB OUT transfers");
        running = 0;
        goto cleanup;
    }

    start_a2jmidid();

    snprintf(status_msg, sizeof(status_msg), "Running: %u Hz / %u frames (Alt %d)",
             current_sample_rate, current_buffer_size, target_alt_setting);
    post_ui_update(status_msg, FALSE, TRUE);

    while (running) {
        if (sample_rate_needs_reinit) {
            sample_rate_needs_reinit = 0;
            if (current_sample_rate != 96000) {
                char err_msg[128];
                snprintf(err_msg, sizeof(err_msg),
                         "Error: JACK switched to %u Hz (96000 Hz required)", current_sample_rate);
                set_stop_reason(err_msg);
                running = 0;
                break;
            }

            if (debug_mode) {
                printf("[INFO] Reconfiguring UAC-8 hardware for sample rate: %u Hz\n", current_sample_rate);
            }
            stream_ready = 0;
            __sync_synchronize();

            cancel_and_wait_transfers(in_transfers, out_transfers);
            if (!running) break;

            in_rem_len = 0;
            ring_head_in = 0;
            ring_tail_in = 0;
            ring_head_out = 0;
            ring_tail_out = 0;
            memset(prev_in_sample, 0, sizeof(prev_in_sample));
            memset(prev_out_sample, 0, sizeof(prev_out_sample));

            target_alt_setting = 2;
            if (configure_uac8_hardware(iface_claimed) < 0) {
                set_stop_reason("Error: Failed to reconfigure UAC-8 hardware");
                running = 0;
                break;
            }

            for (int i = 0; i < NUM_TRANSFERS; i++) {
                memset(out_buffers[i], 0, PACKET_SIZE);
            }
            if (submit_transfer_batch(in_transfers, NUM_TRANSFERS) == 0) {
                set_stop_reason("Error: Failed to resubmit USB IN transfers");
                running = 0;
                break;
            }

            prepare_ring_buffers_and_prefill();
            if (!running) break;

            stream_ready = 1;
            __sync_synchronize();

            if (submit_transfer_batch(out_transfers, NUM_TRANSFERS) == 0) {
                set_stop_reason("Error: Failed to resubmit USB OUT transfers");
                running = 0;
                break;
            }

            snprintf(status_msg, sizeof(status_msg), "Running: %u Hz / %u frames (Alt %d)",
                     current_sample_rate, current_buffer_size, target_alt_setting);
            post_ui_update(status_msg, FALSE, TRUE);
        }
        usleep(100000);
    }

cleanup:
    running = 0;
    stream_ready = 0;
    __sync_synchronize();

    stop_a2jmidid();

    if (jack_client) {
        if (!jack_is_shutdown) {
            jack_deactivate(jack_client);
        }
        jack_client_close(jack_client);
        jack_client = NULL;
    }

    cancel_and_wait_transfers(in_transfers, out_transfers);

    if (usb_thread_started) {
        if (active_transfers > 0) {
            usb_thread_force_exit = 1;
            if (ctx) {
                libusb_interrupt_event_handler(ctx);
            }
        }
        pthread_join(usb_event_thread, NULL);
    }

    stop_spawned_jackd();

    if (active_transfers == 0) {
        for (int i = 0; i < NUM_TRANSFERS; i++) {
            if (out_transfers[i]) libusb_free_transfer(out_transfers[i]);
            if (in_transfers[i])  libusb_free_transfer(in_transfers[i]);
            free(out_buffers[i]);
            free(in_buffers[i]);
        }
    }

    if (dev_handle) {
        if (iface_claimed[1]) libusb_set_interface_alt_setting(dev_handle, 1, 0);
        if (iface_claimed[2]) libusb_set_interface_alt_setting(dev_handle, 2, 0);
        for (int iface = 0; iface <= 2; iface++) {
            if (iface_claimed[iface]) {
                libusb_release_interface(dev_handle, iface);
            }
        }
        libusb_close(dev_handle);
        dev_handle = NULL;
    }

    if (ctx) {
        libusb_exit(ctx);
        ctx = NULL;
    }

    if (!app_shutting_down) {
        char final_msg[128];
        pthread_mutex_lock(&reason_mutex);
        if (stop_reason_msg[0] != '\0') {
            snprintf(final_msg, sizeof(final_msg), "%s", stop_reason_msg);
        } else {
            snprintf(final_msg, sizeof(final_msg), "Stopped (Click Start to run)");
        }
        pthread_mutex_unlock(&reason_mutex);

        g_idle_add(on_worker_finished_idle, strdup(final_msg));
    }

    return NULL;
}

static void on_start_clicked(GtkWidget *widget, gpointer data) {
    (void)widget;
    (void)data;
    if (worker_active) return;

    if (join_needed) {
        pthread_join(audio_thread, NULL);
        join_needed = 0;
    }

    pthread_mutex_lock(&reason_mutex);
    stop_reason_msg[0] = '\0';
    pthread_mutex_unlock(&reason_mutex);

    gtk_label_set_text(GTK_LABEL(lbl_status), "Connecting...");
    gtk_widget_set_sensitive(btn_start, FALSE);
    gtk_widget_set_sensitive(btn_stop, TRUE);

    worker_active = 1;
    running = 1;

    if (pthread_create(&audio_thread, NULL, audio_worker_thread, NULL) != 0) {
        running = 0;
        worker_active = 0;
        gtk_label_set_text(GTK_LABEL(lbl_status), "Error: Failed to create audio worker thread");
        gtk_widget_set_sensitive(btn_start, TRUE);
        gtk_widget_set_sensitive(btn_stop, FALSE);
        return;
    }
    join_needed = 1;
}

static void on_stop_clicked(GtkWidget *widget, gpointer data) {
    (void)widget;
    (void)data;
    if (!worker_active || !running) return;

    set_stop_reason("Stopped (Click Start to run)");
    running = 0;
    if (ctx) {
        libusb_interrupt_event_handler(ctx);
    }

    gtk_label_set_text(GTK_LABEL(lbl_status), "Stopping...");
    gtk_widget_set_sensitive(btn_start, FALSE);
    gtk_widget_set_sensitive(btn_stop, FALSE);
}

static void on_window_destroy(GtkWidget *widget, gpointer data) {
    (void)widget;
    (void)data;
    app_shutting_down = 1;
    running = 0;
    if (ctx) {
        libusb_interrupt_event_handler(ctx);
    }
    if (join_needed) {
        pthread_join(audio_thread, NULL);
        join_needed = 0;
        worker_active = 0;
    }
    stop_a2jmidid();
    stop_spawned_jackd();
    gtk_main_quit();
}

int main(int argc, char *argv[]) {
    gtk_init(&argc, &argv);

    GtkWidget *window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(window), "ZOOM UAC-8 Linux Bridge");

    gtk_window_set_default_size(GTK_WINDOW(window), 450, 180);
    gtk_container_set_border_width(GTK_CONTAINER(window), 20);
    g_signal_connect(window, "destroy", G_CALLBACK(on_window_destroy), NULL);

    GtkWidget *vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 16);
    gtk_container_add(GTK_CONTAINER(window), vbox);

    GtkWidget *hbox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_widget_set_size_request(hbox, -1, 45);

    btn_start = gtk_button_new_with_label("Start");
    btn_stop = gtk_button_new_with_label("Stop");
    gtk_widget_set_sensitive(btn_stop, FALSE);

    g_signal_connect(btn_start, "clicked", G_CALLBACK(on_start_clicked), NULL);
    g_signal_connect(btn_stop, "clicked", G_CALLBACK(on_stop_clicked), NULL);

    gtk_box_pack_start(GTK_BOX(hbox), btn_start, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(hbox), btn_stop, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(vbox), hbox, FALSE, FALSE, 0);

    lbl_status = gtk_label_new("Stopped (Click Start to run)");
    gtk_label_set_line_wrap(GTK_LABEL(lbl_status), TRUE);
    gtk_label_set_justify(GTK_LABEL(lbl_status), GTK_JUSTIFY_CENTER);
    gtk_box_pack_start(GTK_BOX(vbox), lbl_status, TRUE, TRUE, 0);

    gtk_widget_show_all(window);
    gtk_main();

    return 0;
}
