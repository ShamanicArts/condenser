/*
 * condenser-rtc — Native full-duplex Codex Realtime v3 WebRTC sidecar for Condenser.
 *
 * Bridges:
 *   - `codex app-server --enable realtime_conversation` (JSON-RPC over stdio)
 *   - WebRTC Opus 48kHz audio + `oai-events` DataChannel (libdatachannel + libopus)
 *   - PipeWire mic/speaker (pw-record / pw-play, media.role=Communication)
 *   - Local Unix domain control socket (~/.cache/condenser/voice-call.sock)
 *   - Atomic live status JSON (~/.cache/condenser/voice-call-state.json)
 *
 * Zero browser, zero Electron, zero Python, zero local TTS servers, zero API key
 * required (uses WebRTC transport with the user's existing Codex login).
 */
#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <opus/opus.h>
#include <pthread.h>
#include <rtc/rtc.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SAMPLE_RATE 48000
#define CHANNELS 1
#define FRAME_SAMPLES 960 /* 20 ms at 48 kHz */
#define OPUS_PT 111
#define LOCAL_SSRC 0x434f4e44u /* "COND" */
#define MAX_SEEN_HANDOFFS 64
#define PLAY_RING_SAMPLES (SAMPLE_RATE / 2) /* 500 ms ring buffer */
#define PLAY_PREBUF_SAMPLES (FRAME_SAMPLES * 3) /* 60 ms jitter prebuffer */
#define FADE_SAMPLES 96 /* 2 ms smooth click-free edge ramp */

typedef struct {
    char home[512];
    char cache_dir[640];
    char sock_path[704];
    char state_path[704];
    char pid_path[704];
    char log_path[704];
    char codex_bin[256];
    char condenser_bin[512];
    char prompt[16384];
    char initial_say[2048];
    int no_audio;
    int idle_timeout_sec;

    volatile sig_atomic_t running;
    volatile int gathered;
    volatile int dc_open;
    volatile int tr_open;
    volatile int rtc_connected;
    volatile int muted;
    volatile int level_in;
    volatile int level_out;
    volatile int audio_pkts_in;
    volatile int audio_pkts_out;
    volatile time_t last_activity;

    int pc;
    int tr;
    int dc;
    int ctrl_fd;

    pid_t codex_pid;
    int codex_in_fd;
    int codex_out_fd;
    char thread_id[128];
    int rpc_id;
    pthread_mutex_t codex_mu;

    pid_t rec_pid;
    int rec_fd;
    pid_t play_pid;
    int play_fd;
    pid_t last_cua_pid;
    OpusEncoder *enc;
    OpusDecoder *dec;
    pthread_mutex_t play_mu;
    int16_t play_ring[PLAY_RING_SAMPLES];
    size_t play_r;
    size_t play_w;
    size_t play_count;
    bool play_primed;
    bool play_was_active;
    bool rtp_seq_init;
    uint16_t rtp_last_seq;
    int16_t last_sample;

    pthread_mutex_t state_mu;
    char call_state[64];
    char caption_role[32];
    char caption[1024];
    char last_handoff[512];
    char last_error[512];
    char seen_handoffs[MAX_SEEN_HANDOFFS][128];
    int seen_handoff_count;
} App;

static App g;

static void log_msg(const char *tag, const char *msg) {
    FILE *f = fopen(g.log_path, "a");
    if (!f) return;
    fprintf(f, "[%ld] [%s] %s\n", (long)time(NULL), tag, msg ? msg : "");
    fclose(f);
}

static size_t json_escape(const char *src, char *dst, size_t dst_sz) {
    size_t j = 0;
    if (!src) src = "";
    for (size_t i = 0; src[i] && j + 7 < dst_sz; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '"') { dst[j++] = '\\'; dst[j++] = '"'; }
        else if (c == '\\') { dst[j++] = '\\'; dst[j++] = '\\'; }
        else if (c == '\n') { dst[j++] = '\\'; dst[j++] = 'n'; }
        else if (c == '\r') { dst[j++] = '\\'; dst[j++] = 'r'; }
        else if (c == '\t') { dst[j++] = '\\'; dst[j++] = 't'; }
        else if (c < 0x20) { /* skip control chars */ }
        else { dst[j++] = (char)c; }
    }
    dst[j] = '\0';
    return j;
}

/* Extracts a JSON string value for key `"<key>"` starting at `start` (or whole `json`). */
static bool json_extract_str(const char *json, const char *key, char *out, size_t out_sz) {
    if (!json || !key || !out || out_sz == 0) return false;
    out[0] = '\0';
    char needle[128];
    snprintf(needle, sizeof(needle), "\"%s\"", key);
    const char *p = strstr(json, needle);
    if (!p) return false;
    p += strlen(needle);
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p != ':') return false;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p != '"') return false;
    p++;
    size_t j = 0;
    while (*p && *p != '"' && j + 1 < out_sz) {
        if (*p == '\\' && p[1]) {
            p++;
            if (*p == 'n') out[j++] = '\n';
            else if (*p == 'r') out[j++] = '\r';
            else if (*p == 't') out[j++] = '\t';
            else if (*p == 'u' && p[1] && p[2] && p[3] && p[4]) {
                unsigned int cp = 0;
                if (sscanf(p + 1, "%4x", &cp) == 1 && cp < 0x80) out[j++] = (char)cp;
                p += 4;
            } else {
                out[j++] = *p;
            }
            p++;
        } else {
            out[j++] = *p++;
        }
    }
    out[j] = '\0';
    return true;
}

static void write_state_file(void) {
    char tmp[768];
    snprintf(tmp, sizeof(tmp), "%s.tmp", g.state_path);
    char e_state[128], e_role[64], e_cap[2048], e_ho[1024], e_err[1024], e_tid[256];
    pthread_mutex_lock(&g.state_mu);
    json_escape(g.call_state, e_state, sizeof(e_state));
    json_escape(g.caption_role, e_role, sizeof(e_role));
    json_escape(g.caption, e_cap, sizeof(e_cap));
    json_escape(g.last_handoff, e_ho, sizeof(e_ho));
    json_escape(g.last_error, e_err, sizeof(e_err));
    json_escape(g.thread_id, e_tid, sizeof(e_tid));
    pthread_mutex_unlock(&g.state_mu);

    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f,
        "{\"active\":%s,\"connected\":%s,\"muted\":%s,\"state\":\"%s\","
        "\"thread_id\":\"%s\",\"level_in\":%d,\"level_out\":%d,"
        "\"pkts_in\":%d,\"pkts_out\":%d,\"caption_role\":\"%s\","
        "\"caption\":\"%s\",\"last_handoff\":\"%s\",\"error\":\"%s\",\"ts\":%ld}\n",
        g.running ? "true" : "false",
        (g.dc_open && g.tr_open) ? "true" : "false",
        g.muted ? "true" : "false",
        e_state, e_tid, g.level_in, g.level_out,
        g.audio_pkts_in, g.audio_pkts_out,
        e_role, e_cap, e_ho, e_err, (long)time(NULL));
    fclose(f);
    rename(tmp, g.state_path);
}

static void set_call_state(const char *st) {
    pthread_mutex_lock(&g.state_mu);
    snprintf(g.call_state, sizeof(g.call_state), "%s", st);
    pthread_mutex_unlock(&g.state_mu);
    write_state_file();
}

static void set_caption(const char *role, const char *text, bool append) {
    pthread_mutex_lock(&g.state_mu);
    if (!append || strcmp(g.caption_role, role) != 0) {
        snprintf(g.caption_role, sizeof(g.caption_role), "%s", role);
        snprintf(g.caption, sizeof(g.caption), "%s", text);
    } else {
        size_t cur = strlen(g.caption);
        if (cur + 1 < sizeof(g.caption)) {
            snprintf(g.caption + cur, sizeof(g.caption) - cur, "%s", text);
        }
    }
    pthread_mutex_unlock(&g.state_mu);
    g.last_activity = time(NULL);
    write_state_file();
}

static int codex_send_raw(const char *line) {
    pthread_mutex_lock(&g.codex_mu);
    if (g.codex_in_fd < 0) {
        pthread_mutex_unlock(&g.codex_mu);
        return -1;
    }
    size_t len = strlen(line);
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(g.codex_in_fd, line + off, len - off);
        if (w <= 0) {
            if (errno == EINTR) continue;
            pthread_mutex_unlock(&g.codex_mu);
            return -1;
        }
        off += (size_t)w;
    }
    pthread_mutex_unlock(&g.codex_mu);
    return 0;
}

static int codex_append_speech(const char *text) {
    if (!text || !text[0] || !g.thread_id[0]) return -1;
    char et[4096], buf[4608];
    json_escape(text, et, sizeof(et));
    int id = __sync_add_and_fetch(&g.rpc_id, 1);
    snprintf(buf, sizeof(buf),
        "{\"jsonrpc\":\"2.0\",\"id\":%d,\"method\":\"thread/realtime/appendSpeech\","
        "\"params\":{\"threadId\":\"%s\",\"text\":\"%s\"}}\n",
        id, g.thread_id, et);
    g.last_activity = time(NULL);
    log_msg("say", text);
    return codex_send_raw(buf);
}

static int codex_append_text(const char *role, const char *text) {
    if (!text || !text[0] || !g.thread_id[0]) return -1;
    char et[8192], buf[8704];
    json_escape(text, et, sizeof(et));
    int id = __sync_add_and_fetch(&g.rpc_id, 1);
    snprintf(buf, sizeof(buf),
        "{\"jsonrpc\":\"2.0\",\"id\":%d,\"method\":\"thread/realtime/appendText\","
        "\"params\":{\"threadId\":\"%s\",\"role\":\"%s\",\"text\":\"%s\"}}\n",
        id, g.thread_id, role ? role : "developer", et);
    g.last_activity = time(NULL);
    log_msg("ctx", text);
    return codex_send_raw(buf);
}

static void codex_stop_realtime(void) {
    if (!g.thread_id[0]) return;
    char buf[256];
    int id = __sync_add_and_fetch(&g.rpc_id, 1);
    snprintf(buf, sizeof(buf),
        "{\"jsonrpc\":\"2.0\",\"id\":%d,\"method\":\"thread/realtime/stop\","
        "\"params\":{\"threadId\":\"%s\"}}\n",
        id, g.thread_id);
    codex_send_raw(buf);
}

static bool handoff_already_seen(const char *hid) {
    if (!hid || !hid[0]) return false;
    pthread_mutex_lock(&g.state_mu);
    for (int i = 0; i < g.seen_handoff_count; i++) {
        if (strcmp(g.seen_handoffs[i], hid) == 0) {
            pthread_mutex_unlock(&g.state_mu);
            return true;
        }
    }
    if (g.seen_handoff_count < MAX_SEEN_HANDOFFS) {
        snprintf(g.seen_handoffs[g.seen_handoff_count++], 128, "%s", hid);
    }
    pthread_mutex_unlock(&g.state_mu);
    return false;
}

static void write_cua_kill_marker(void);

static void kill_active_cua_tree(void) {
    pid_t p1 = g.last_cua_pid;
    pid_t p2 = -1;
    char pp[704];
    snprintf(pp, sizeof(pp), "%s/cua-job.pid", g.cache_dir);
    FILE *f = fopen(pp, "r");
    if (f) {
        long oldp = 0;
        if (fscanf(f, "%ld", &oldp) == 1 && oldp > 1 && oldp != (long)getpid()) {
            p2 = (pid_t)oldp;
        }
        fclose(f);
        unlink(pp);
    }
    bool had_live = false;
    if (p1 > 1 && kill(p1, 0) == 0) had_live = true;
    if (p2 > 1 && kill(p2, 0) == 0) had_live = true;
    if (had_live) {
        write_cua_kill_marker();
        /* Send SIGINT first so agy sends CancelTurn to its daemon, then SIGKILL */
        if (p1 > 1) { kill(-p1, SIGINT); kill(p1, SIGINT); }
        if (p2 > 1 && p2 != p1) { kill(-p2, SIGINT); kill(p2, SIGINT); }
        usleep(220000);
        if (p1 > 1) { kill(-p1, SIGKILL); kill(p1, SIGKILL); }
        if (p2 > 1 && p2 != p1) { kill(-p2, SIGKILL); kill(p2, SIGKILL); }
    }
    g.last_cua_pid = -1;
}

static void dispatch_handoff_to_condenser(const char *hid, const char *text) {
    if (!text || !text[0]) return;
    if (handoff_already_seen(hid)) return;
    /* Reap any superseded in-flight handoff immediately so agy/MCP threads NEVER pile up! */
    kill_active_cua_tree();
    log_msg("handoff", text);
    pthread_mutex_lock(&g.state_mu);
    snprintf(g.last_handoff, sizeof(g.last_handoff), "%s", text);
    snprintf(g.call_state, sizeof(g.call_state), "working");
    pthread_mutex_unlock(&g.state_mu);
    write_state_file();

    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) { dup2(dn, 0); dup2(dn, 1); dup2(dn, 2); if (dn > 2) close(dn); }
        execl(g.condenser_bin, g.condenser_bin, "cua-bg", "--from-call", text, (char *)NULL);
        execlp("condenser", "condenser", "cua-bg", "--from-call", text, (char *)NULL);
        _exit(127);
    } else if (pid > 0) {
        g.last_cua_pid = pid;
        char pp[704];
        snprintf(pp, sizeof(pp), "%s/cua-job.pid", g.cache_dir);
        FILE *pf = fopen(pp, "w");
        if (pf) { fprintf(pf, "%d\n", (int)pid); fclose(pf); }
    }
}

static bool str_ends_with(const char *s, const char *suf) {
    size_t sl = strlen(s), fl = strlen(suf);
    return sl >= fl && strcmp(s + sl - fl, suf) == 0;
}

static bool text_means_hangup(const char *s) {
    if (!s || !s[0]) return false;
    char lo[160];
    size_t j = 0;
    bool prev_sp = true;
    for (size_t i = 0; s[i] && j + 1 < sizeof(lo); i++) {
        char c = s[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (c >= 'a' && c <= 'z') { lo[j++] = c; prev_sp = false; }
        else if (!prev_sp) { lo[j++] = ' '; prev_sp = true; }
    }
    while (j > 0 && lo[j - 1] == ' ') j--;
    lo[j] = '\0';
    if (j == 0 || j > 96) return false;
    if (strstr(lo, "finish this call") != NULL || strstr(lo, "end this call") != NULL ||
        strstr(lo, "hang up the call") != NULL || strstr(lo, "hanging up") != NULL) {
        return true;
    }
    if (j > 36) return false;
    if (strcmp(lo, "bye") == 0 || strcmp(lo, "goodbye") == 0 ||
        strcmp(lo, "see ya") == 0 || strcmp(lo, "see you") == 0 ||
        strcmp(lo, "hang up") == 0 || strcmp(lo, "end call") == 0 ||
        strcmp(lo, "end the call") == 0 || strcmp(lo, "disconnect") == 0 ||
        strcmp(lo, "stop call") == 0 || strcmp(lo, "leave call") == 0 ||
        strcmp(lo, "goodbye condenser") == 0) {
        return true;
    }
    return str_ends_with(lo, " bye") || str_ends_with(lo, " goodbye") ||
           str_ends_with(lo, " hang up") || str_ends_with(lo, " end call") ||
           str_ends_with(lo, " stop call") || str_ends_with(lo, " see ya");
}

static void write_cua_kill_marker(void) {
    char kp[704], bp[704];
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    long long ns = (long long)ts.tv_sec * 1000000000LL + (long long)ts.tv_nsec;
    snprintf(kp, sizeof(kp), "%s/cua-kill", g.cache_dir);
    FILE *f = fopen(kp, "w");
    if (f) { fprintf(f, "%lld\n", ns); fclose(f); }
    /* Sever warm brain-session so a killed server-side turn never collides with the next handoff! */
    snprintf(bp, sizeof(bp), "%s/brain-session.json", g.cache_dir);
    unlink(bp);
}

static bool text_means_abort_agent(const char *s) {
    if (!s || !s[0]) return false;
    char lo[256];
    size_t j = 0;
    bool prev_sp = true;
    for (size_t i = 0; s[i] && j + 1 < sizeof(lo); i++) {
        char c = s[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (c >= 'a' && c <= 'z') { lo[j++] = c; prev_sp = false; }
        else if (!prev_sp) { lo[j++] = ' '; prev_sp = true; }
    }
    while (j > 0 && lo[j - 1] == ' ') j--;
    lo[j] = '\0';
    if (j == 0) return false;
    return strcmp(lo, "stop") == 0 || strcmp(lo, "stop it") == 0 || strcmp(lo, "abort") == 0 ||
           strcmp(lo, "cancel") == 0 || strcmp(lo, "cancel that") == 0 ||
           strstr(lo, "stop your background agent") != NULL ||
           strstr(lo, "stop the background agent") != NULL ||
           strstr(lo, "why are you sending") != NULL ||
           strstr(lo, "why havent you stopped") != NULL ||
           strstr(lo, "you got that wrong") != NULL ||
           strstr(lo, "you fucked it up") != NULL ||
           strstr(lo, "stop sending") != NULL;
}

static void handle_oai_event(const char *json) {
    if (!json || !json[0]) return;
    char type[128];
    if (!json_extract_str(json, "type", type, sizeof(type))) return;

    if (strcmp(type, "session.started") == 0) {
        set_call_state("live");
        return;
    }
    if (strcmp(type, "input_audio_buffer.speech_started") == 0) {
        set_call_state("listening");
        g.last_activity = time(NULL);
        return;
    }
    if (strcmp(type, "input_audio_buffer.speech_stopped") == 0) {
        set_call_state("thinking");
        g.last_activity = time(NULL);
        return;
    }
    if (strcmp(type, "delegation.created") == 0) {
        const char *item = strstr(json, "\"item\"");
        if (!item) return;
        char itype[64], target[64], hid[128], text[2048];
        if (!json_extract_str(item, "type", itype, sizeof(itype)) || strcmp(itype, "delegation") != 0) return;
        if (!json_extract_str(item, "target", target, sizeof(target)) || strcmp(target, "client") != 0) return;
        json_extract_str(item, "id", hid, sizeof(hid));
        const char *content = strstr(item, "\"content\"");
        if (content && json_extract_str(content, "text", text, sizeof(text)) && text[0]) {
            if (text_means_hangup(text)) {
                log_msg("hangup-handoff", text);
                g.running = 0;
                return;
            }
            if (text_means_abort_agent(text)) {
                log_msg("abort-handoff", text);
                write_cua_kill_marker();
                kill_active_cua_tree();
                set_call_state("live");
                codex_append_text("developer", "User halted the background desktop agent. All pending GUI actions are now hard-blocked until a new task is given.");
                codex_append_speech("Stopped. Background agent halted.");
                return;
            }
            dispatch_handoff_to_condenser(hid, text);
        }
        return;
    }
    if (strcmp(type, "turn.done") == 0) {
        char role[32], tr[1024];
        if (json_extract_str(json, "role", role, sizeof(role)) &&
            json_extract_str(json, "transcript", tr, sizeof(tr)) && tr[0]) {
            set_caption(role, tr, false);
            if (strcmp(role, "user") == 0 && text_means_hangup(tr)) {
                log_msg("hangup", tr);
                g.running = 0;
            } else if (strcmp(role, "user") == 0 && text_means_abort_agent(tr)) {
                log_msg("abort-voice", tr);
                write_cua_kill_marker();
                kill_active_cua_tree();
            }
        }
        return;
    }
    if (strcmp(type, "conversation.item.input_audio_transcription.completed") == 0 ||
        strcmp(type, "conversation.input_transcript.turn_marked") == 0) {
        char tr[1024];
        if (json_extract_str(json, "transcript", tr, sizeof(tr)) || json_extract_str(json, "text", tr, sizeof(tr))) {
            if (tr[0]) {
                set_caption("user", tr, false);
                if (text_means_hangup(tr)) {
                    log_msg("hangup", tr);
                    g.running = 0;
                }
            }
        }
        return;
    }
    if (strcmp(type, "response.output_audio_transcript.delta") == 0 ||
        strcmp(type, "response.audio.transcript.delta") == 0 ||
        strcmp(type, "conversation.output_transcript.delta") == 0 ||
        strcmp(type, "turn.delta") == 0 ||
        strcmp(type, "output_transcript.added") == 0) {
        char delta[512];
        if ((json_extract_str(json, "delta", delta, sizeof(delta)) || json_extract_str(json, "text", delta, sizeof(delta))) && delta[0]) {
            set_caption("assistant", delta, true);
            set_call_state("speaking");
        }
        return;
    }
    if (strcmp(type, "response.output_audio_transcript.done") == 0 ||
        strcmp(type, "conversation.output_transcript.done") == 0) {
        char tr[1024];
        if ((json_extract_str(json, "transcript", tr, sizeof(tr)) || json_extract_str(json, "text", tr, sizeof(tr))) && tr[0]) {
            set_caption("assistant", tr, false);
        }
        set_call_state("live");
        return;
    }
    if (strcmp(type, "error") == 0) {
        char msg[512];
        if (json_extract_str(json, "message", msg, sizeof(msg)) && msg[0]) {
            pthread_mutex_lock(&g.state_mu);
            snprintf(g.last_error, sizeof(g.last_error), "%s", msg);
            pthread_mutex_unlock(&g.state_mu);
            log_msg("oai-err", msg);
            write_state_file();
        }
    }
}

static int compute_rms_level(const int16_t *pcm, int samples) {
    if (samples <= 0) return 0;
    double sum = 0.0;
    for (int i = 0; i < samples; i++) {
        double v = (double)pcm[i];
        sum += v * v;
    }
    double rms = sqrt(sum / (double)samples);
    int lvl = (int)((rms * 100.0) / 5500.0);
    if (lvl < 4) lvl = 4;
    if (lvl > 100) lvl = 100;
    return lvl;
}

static void play_ring_push(const int16_t *pcm, int ns) {
    if (ns <= 0) return;
    pthread_mutex_lock(&g.play_mu);
    for (int i = 0; i < ns; i++) {
        if (g.play_count == PLAY_RING_SAMPLES) {
            /* Overflow: drop oldest sample to keep latency bounded */
            g.play_r = (g.play_r + 1) % PLAY_RING_SAMPLES;
            g.play_count--;
        }
        g.play_ring[g.play_w] = pcm[i];
        g.play_w = (g.play_w + 1) % PLAY_RING_SAMPLES;
        g.play_count++;
    }
    if (!g.play_primed && g.play_count >= PLAY_PREBUF_SAMPLES) {
        g.play_primed = true;
    }
    pthread_mutex_unlock(&g.play_mu);
}

static void start_pipewire_playback(void);

static void *play_thread_fn(void *arg) {
    (void)arg;
    if (g.no_audio) return NULL;
    start_pipewire_playback();
    if (g.play_fd < 0) return NULL;

    int16_t out[FRAME_SAMPLES];
    int empty_streak = 0;

    while (g.running) {
        bool have_audio = false;
        size_t took = 0;
        pthread_mutex_lock(&g.play_mu);
        if (g.play_primed && g.play_count > 0) {
            size_t n = g.play_count < FRAME_SAMPLES ? g.play_count : FRAME_SAMPLES;
            for (size_t i = 0; i < n; i++) {
                out[i] = g.play_ring[g.play_r];
                g.play_r = (g.play_r + 1) % PLAY_RING_SAMPLES;
            }
            g.play_count -= n;
            took = n;
            have_audio = true;
            empty_streak = 0;
        } else if (g.play_primed) {
            empty_streak++;
            if (empty_streak >= 4) {
                g.play_primed = false;
                empty_streak = 0;
            }
        }
        pthread_mutex_unlock(&g.play_mu);

        if (have_audio) {
            if (!g.play_was_active) {
                /* Smooth 2 ms fade-in from silence to prevent burst-start clicks */
                size_t ramp = took < FADE_SAMPLES ? took : FADE_SAMPLES;
                for (size_t i = 0; i < ramp; i++) {
                    out[i] = (int16_t)((out[i] * (int32_t)i) / (int32_t)ramp);
                }
                g.play_was_active = true;
            }
            if (took < FRAME_SAMPLES) {
                size_t ramp = took < FADE_SAMPLES ? took : FADE_SAMPLES;
                size_t start = took - ramp;
                for (size_t i = 0; i < ramp; i++) {
                    out[start + i] = (int16_t)((out[start + i] * (int32_t)(ramp - 1 - i)) / (int32_t)ramp);
                }
                memset(out + took, 0, (FRAME_SAMPLES - took) * sizeof(int16_t));
                g.play_was_active = false;
                g.last_sample = 0;
            } else {
                g.last_sample = out[FRAME_SAMPLES - 1];
            }
        } else {
            if (g.play_was_active && g.last_sample != 0) {
                for (size_t i = 0; i < FADE_SAMPLES; i++) {
                    out[i] = (int16_t)((g.last_sample * (int32_t)(FADE_SAMPLES - 1 - i)) / (int32_t)FADE_SAMPLES);
                }
                memset(out + FADE_SAMPLES, 0, (FRAME_SAMPLES - FADE_SAMPLES) * sizeof(int16_t));
                g.play_was_active = false;
                g.last_sample = 0;
            } else {
                memset(out, 0, sizeof(out));
                g.play_was_active = false;
            }
        }

        /* Pipe is sized to 4096 bytes (~42 ms), so write() naturally paces to PipeWire's hardware DAC clock! */
        const unsigned char *bp = (const unsigned char *)out;
        size_t rem = sizeof(out);
        while (rem > 0 && g.running && g.play_fd >= 0) {
            ssize_t w = write(g.play_fd, bp, rem);
            if (w <= 0) {
                if (w < 0 && errno == EINTR) continue;
                goto done;
            }
            bp += (size_t)w;
            rem -= (size_t)w;
        }
    }
done:
    return NULL;
}

static void start_pipewire_playback(void) {
    if (g.no_audio || g.play_fd >= 0) return;
    int fds[2];
    if (pipe(fds) != 0) return;
    (void)fcntl(fds[1], F_SETPIPE_SZ, 4096);
    pid_t pid = fork();
    if (pid == 0) {
        close(fds[1]);
        dup2(fds[0], STDIN_FILENO);
        close(fds[0]);
        int dn = open("/dev/null", O_WRONLY);
        if (dn >= 0) { dup2(dn, STDOUT_FILENO); dup2(dn, STDERR_FILENO); close(dn); }
        execlp("pw-cat", "pw-cat", "--playback", "--raw",
               "--rate", "48000", "--channels", "1", "--format", "s16",
               "--latency", "40ms",
               "--properties", "media.role=Communication", "-", (char *)NULL);
        execlp("pw-play", "pw-play", "--raw",
               "--rate", "48000", "--channels", "1", "--format", "s16", "-", (char *)NULL);
        _exit(127);
    }
    close(fds[0]);
    g.play_pid = pid;
    g.play_fd = fds[1];
}

static void *mic_thread_fn(void *arg) {
    (void)arg;
    if (g.no_audio) return NULL;
    int fds[2];
    if (pipe(fds) != 0) return NULL;
    pid_t pid = fork();
    if (pid == 0) {
        close(fds[0]);
        dup2(fds[1], STDOUT_FILENO);
        close(fds[1]);
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) { dup2(dn, STDIN_FILENO); dup2(dn, STDERR_FILENO); close(dn); }
        execlp("pw-cat", "pw-cat", "--record", "--raw",
               "--rate", "48000", "--channels", "1", "--format", "s16",
               "--properties", "media.role=Communication", "-", (char *)NULL);
        execlp("pw-record", "pw-record", "--raw",
               "--rate", "48000", "--channels", "1", "--format", "s16", "-", (char *)NULL);
        _exit(127);
    }
    close(fds[1]);
    g.rec_pid = pid;
    g.rec_fd = fds[0];

    int16_t pcm[FRAME_SAMPLES];
    unsigned char rtp[12 + 1276];
    uint16_t seq = 1;
    uint32_t ts = 0;

    while (g.running) {
        size_t need = sizeof(pcm);
        size_t got = 0;
        while (got < need && g.running) {
            ssize_t r = read(g.rec_fd, ((unsigned char *)pcm) + got, need - got);
            if (r <= 0) {
                if (r < 0 && errno == EINTR) continue;
                goto done;
            }
            got += (size_t)r;
        }
        if (!g.running) break;

        if (g.muted) {
            g.level_in = 4;
            memset(pcm, 0, sizeof(pcm));
        } else {
            g.level_in = compute_rms_level(pcm, FRAME_SAMPLES);
        }

        if (g.tr_open && g.enc) {
            int olen = opus_encode(g.enc, pcm, FRAME_SAMPLES, rtp + 12, 1276);
            if (olen > 0) {
                rtp[0] = 0x80; /* V=2 */
                rtp[1] = OPUS_PT;
                rtp[2] = (unsigned char)(seq >> 8);
                rtp[3] = (unsigned char)(seq & 0xff);
                rtp[4] = (unsigned char)(ts >> 24);
                rtp[5] = (unsigned char)((ts >> 16) & 0xff);
                rtp[6] = (unsigned char)((ts >> 8) & 0xff);
                rtp[7] = (unsigned char)(ts & 0xff);
                rtp[8] = (unsigned char)(LOCAL_SSRC >> 24);
                rtp[9] = (unsigned char)((LOCAL_SSRC >> 16) & 0xff);
                rtp[10] = (unsigned char)((LOCAL_SSRC >> 8) & 0xff);
                rtp[11] = (unsigned char)(LOCAL_SSRC & 0xff);
                rtcSendMessage(g.tr, (const char *)rtp, 12 + olen);
                g.audio_pkts_out++;
                seq++;
                ts += FRAME_SAMPLES;
            }
        }
    }
done:
    if (g.rec_fd >= 0) { close(g.rec_fd); g.rec_fd = -1; }
    if (g.rec_pid > 0) { kill(g.rec_pid, SIGTERM); waitpid(g.rec_pid, NULL, 0); g.rec_pid = -1; }
    return NULL;
}

/* libdatachannel callbacks */
static void cb_gather(int pc, rtcGatheringState st, void *ptr) {
    (void)pc; (void)ptr;
    if (st == RTC_GATHERING_COMPLETE) g.gathered = 1;
}

static void cb_state(int pc, rtcState st, void *ptr) {
    (void)pc; (void)ptr;
    if (st == RTC_CONNECTED) {
        g.rtc_connected = 1;
        set_call_state("live");
    } else if (st == RTC_FAILED || st == RTC_CLOSED) {
        log_msg("rtc", st == RTC_FAILED ? "failed" : "closed");
        g.running = 0;
    }
}

static void cb_dc_open(int id, void *ptr) {
    (void)id; (void)ptr;
    g.dc_open = 1;
    log_msg("rtc", "dc oai-events open");
    set_call_state("live");
}

static void cb_dc_msg(int id, const char *msg, int size, void *ptr) {
    (void)id; (void)ptr;
    if (!msg) return;
    if (size < 0) {
        handle_oai_event(msg);
    } else {
        char *buf = malloc((size_t)size + 1);
        if (!buf) return;
        memcpy(buf, msg, (size_t)size);
        buf[size] = '\0';
        handle_oai_event(buf);
        free(buf);
    }
}

static void cb_tr_open(int id, void *ptr) {
    (void)id; (void)ptr;
    g.tr_open = 1;
    log_msg("rtc", "audio track open");
}

static void cb_tr_msg(int id, const char *msg, int size, void *ptr) {
    (void)id; (void)ptr;
    if (!msg || size <= 12) return;
    const unsigned char *u = (const unsigned char *)msg;
    if ((u[0] & 0xc0) != 0x80) return; /* RTP v2 */
    /* Drop RTCP-mux packets (PT 192..223 / masked 64..95) and any non-Opus payload! */
    if (u[1] >= 192 && u[1] <= 223) return;
    uint8_t pt = u[1] & 0x7f;
    if (pt != OPUS_PT) return;

    uint16_t seq = (uint16_t)(((uint16_t)u[2] << 8) | (uint16_t)u[3]);
    int cc = u[0] & 0x0f;
    int ext = (u[0] & 0x10) != 0;
    int pad = (u[0] & 0x20) != 0;
    int off = 12 + cc * 4;
    if (off >= size) return;
    if (ext) {
        if (off + 4 > size) return;
        int ext_words = ((int)u[off + 2] << 8) | (int)u[off + 3];
        off += 4 + ext_words * 4;
        if (off >= size) return;
    }
    int payload_len = size - off;
    if (pad && payload_len > 0) {
        int pad_len = u[size - 1];
        if (pad_len > 0 && pad_len <= payload_len) payload_len -= pad_len;
    }
    if (payload_len <= 0) return;

    g.audio_pkts_in++;
    if (!g.dec) return;
    int16_t pcm[FRAME_SAMPLES * 4];

    /* Single-packet loss concealment (Opus PLC) if one sequence number was skipped */
    if (g.rtp_seq_init) {
        uint16_t diff = (uint16_t)(seq - g.rtp_last_seq);
        if (diff == 0 || diff > 32768) {
            /* Duplicate or out-of-order stale packet: drop cleanly */
            return;
        }
        if (diff == 2) {
            int plc_ns = opus_decode(g.dec, NULL, 0, pcm, FRAME_SAMPLES, 0);
            if (plc_ns > 0 && !g.no_audio) play_ring_push(pcm, plc_ns);
        }
    }
    g.rtp_seq_init = true;
    g.rtp_last_seq = seq;

    int ns = opus_decode(g.dec, u + off, payload_len, pcm, FRAME_SAMPLES * 4, 0);
    if (ns <= 0) return;

    int lvl = compute_rms_level(pcm, ns);
    g.level_out = lvl;
    if (lvl > 10) g.last_activity = time(NULL);

    if (!g.no_audio) {
        play_ring_push(pcm, ns);
    }
}

/* Codex app-server reader thread */
static void *codex_reader_fn(void *arg) {
    (void)arg;
    FILE *fp = fdopen(g.codex_out_fd, "r");
    if (!fp) return NULL;
    char *line = NULL;
    size_t cap = 0;
    ssize_t n;
    while (g.running && (n = getline(&line, &cap, fp)) > 0) {
        if ((strstr(line, "\"id\":2") || strstr(line, "\"id\": 2")) && strstr(line, "\"thread\"")) {
            const char *th = strstr(line, "\"thread\"");
            char tid[128];
            if (th && json_extract_str(th, "id", tid, sizeof(tid)) && tid[0]) {
                pthread_mutex_lock(&g.state_mu);
                snprintf(g.thread_id, sizeof(g.thread_id), "%s", tid);
                pthread_mutex_unlock(&g.state_mu);
                log_msg("codex-thread", tid);

                /* Send thread/realtime/start with gathered WebRTC offer SDP */
                char sdp[16384];
                int sn = rtcGetLocalDescription(g.pc, sdp, sizeof(sdp));
                if (sn > 0) {
                    /* Normalize to CRLF */
                    char sdp_crlf[20480];
                    size_t k = 0;
                    for (int i = 0; sdp[i] && k + 3 < sizeof(sdp_crlf); i++) {
                        if (sdp[i] == '\r') continue;
                        if (sdp[i] == '\n') { sdp_crlf[k++] = '\r'; sdp_crlf[k++] = '\n'; }
                        else sdp_crlf[k++] = sdp[i];
                    }
                    sdp_crlf[k] = '\0';
                    size_t req_sz = k * 2 + strlen(g.prompt) * 4 + 2048;
                    char *esdp = malloc(k * 2 + 64);
                    char *eprompt = malloc(strlen(g.prompt) * 2 + 64);
                    char *req = malloc(req_sz);
                    if (esdp && eprompt && req) {
                        json_escape(sdp_crlf, esdp, k * 2 + 64);
                        json_escape(g.prompt, eprompt, strlen(g.prompt) * 2 + 64);
                        snprintf(req, req_sz,
                            "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"thread/realtime/start\","
                            "\"params\":{\"threadId\":\"%s\",\"outputModality\":\"audio\","
                            "\"version\":\"v3\",\"includeStartupContext\":false,"
                            "\"transport\":{\"type\":\"webrtc\",\"sdp\":\"%s\"},"
                            "\"clientManagedHandoffs\":true,\"delegationAckFiller\":true,"
                            "\"initialItems\":[{\"role\":\"developer\",\"text\":\"%s\"}],"
                            "\"prompt\":\"%s\"}}\n",
                            g.thread_id, esdp, eprompt, eprompt);
                        codex_send_raw(req);
                    }
                    free(esdp); free(eprompt); free(req);
                }
            }
        } else if (strstr(line, "\"thread/realtime/sdp\"")) {
            char ans[24576];
            if (json_extract_str(line, "sdp", ans, sizeof(ans)) && ans[0]) {
                int rc = rtcSetRemoteDescription(g.pc, ans, "answer");
                char msg[64];
                snprintf(msg, sizeof(msg), "remote sdp applied rc=%d", rc);
                log_msg("rtc", msg);
            }
        } else if (strstr(line, "\"thread/realtime/started\"")) {
            log_msg("codex", "realtime started");
        } else if (strstr(line, "\"thread/realtime/error\"")) {
            char em[512];
            json_extract_str(line, "message", em, sizeof(em));
            pthread_mutex_lock(&g.state_mu);
            snprintf(g.last_error, sizeof(g.last_error), "%s", em[0] ? em : "realtime error");
            snprintf(g.call_state, sizeof(g.call_state), "error");
            pthread_mutex_unlock(&g.state_mu);
            log_msg("codex-err", em);
            write_state_file();
            g.running = 0;
        } else if (strstr(line, "\"thread/realtime/closed\"")) {
            log_msg("codex", "realtime closed");
            g.running = 0;
        } else if (strstr(line, "\"thread/realtime/transcript/done\"")) {
            char role[32], tr[1024];
            json_extract_str(line, "role", role, sizeof(role));
            json_extract_str(line, "text", tr, sizeof(tr));
            if (tr[0]) set_caption(role[0] ? role : "assistant", tr, false);
        }
    }
    free(line);
    fclose(fp);
    g.codex_out_fd = -1;
    g.running = 0;
    return NULL;
}

/* Control socket server thread: SAY / CTX / MUTE / UNMUTE / STATUS / STOP */
static void *ctrl_thread_fn(void *arg) {
    (void)arg;
    unlink(g.sock_path);
    int sfd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sfd < 0) return NULL;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", g.sock_path);
    if (bind(sfd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(sfd, 16) != 0) {
        close(sfd);
        return NULL;
    }
    g.ctrl_fd = sfd;

    struct timeval tv = {0, 200000};
    setsockopt(sfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    while (g.running) {
        int cfd = accept(sfd, NULL, NULL);
        if (cfd < 0) continue;
        char buf[8192];
        ssize_t n = read(cfd, buf, sizeof(buf) - 1);
        if (n > 0) {
            buf[n] = '\0';
            while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = '\0';
            if (strncmp(buf, "SAY ", 4) == 0) {
                int rc = codex_append_speech(buf + 4);
                const char *r = (rc == 0) ? "{\"ok\":true}\n" : "{\"ok\":false}\n";
                (void)write(cfd, r, strlen(r));
            } else if (strncmp(buf, "CTX ", 4) == 0) {
                int rc = codex_append_text("developer", buf + 4);
                const char *r = (rc == 0) ? "{\"ok\":true}\n" : "{\"ok\":false}\n";
                (void)write(cfd, r, strlen(r));
            } else if (strncmp(buf, "ASK ", 4) == 0) {
                int rc = codex_append_text("user", buf + 4);
                if (rc == 0 && g.dc_open && g.dc >= 0) {
                    const char *rcmd = "{\"type\":\"response.create\"}";
                    rtcSendMessage(g.dc, rcmd, (int)strlen(rcmd));
                }
                const char *r = (rc == 0) ? "{\"ok\":true}\n" : "{\"ok\":false}\n";
                (void)write(cfd, r, strlen(r));
            } else if (strcmp(buf, "MUTE") == 0) {
                g.muted = 1;
                write_state_file();
                (void)write(cfd, "{\"ok\":true,\"muted\":true}\n", 25);
            } else if (strcmp(buf, "UNMUTE") == 0) {
                g.muted = 0;
                write_state_file();
                (void)write(cfd, "{\"ok\":true,\"muted\":false}\n", 26);
            } else if (strcmp(buf, "STATUS") == 0) {
                write_state_file();
                FILE *sf = fopen(g.state_path, "r");
                if (sf) {
                    char sb[4096];
                    size_t rn = fread(sb, 1, sizeof(sb) - 1, sf);
                    fclose(sf);
                    if (rn > 0) (void)write(cfd, sb, rn);
                } else {
                    (void)write(cfd, "{\"active\":true}\n", 16);
                }
            } else if (strcmp(buf, "STOP") == 0) {
                (void)write(cfd, "{\"ok\":true,\"stopping\":true}\n", 28);
                close(cfd);
                g.running = 0;
                break;
            } else {
                (void)write(cfd, "{\"ok\":false,\"error\":\"unknown command\"}\n", 39);
            }
        }
        close(cfd);
    }
    close(sfd);
    g.ctrl_fd = -1;
    unlink(g.sock_path);
    return NULL;
}

static void on_signal(int sig) {
    (void)sig;
    g.running = 0;
}

static void ensure_dir(const char *path) {
    struct stat st;
    if (stat(path, &st) == 0) return;
    mkdir(path, 0755);
}

int main(int argc, char **argv) {
    memset(&g, 0, sizeof(g));
    g.running = 1;
    g.pc = -1; g.tr = -1; g.dc = -1; g.ctrl_fd = -1;
    g.codex_in_fd = -1; g.codex_out_fd = -1; g.codex_pid = -1;
    g.rec_fd = -1; g.rec_pid = -1; g.play_fd = -1; g.play_pid = -1; g.last_cua_pid = -1;
    g.rpc_id = 10;
    g.idle_timeout_sec = 300;
    g.last_activity = time(NULL);
    pthread_mutex_init(&g.codex_mu, NULL);
    pthread_mutex_init(&g.play_mu, NULL);
    pthread_mutex_init(&g.state_mu, NULL);

    const char *env_home = getenv("HOME");
    snprintf(g.home, sizeof(g.home), "%s", env_home ? env_home : "/tmp");
    const char *env_codex = getenv("CONDENSER_CODEX_BIN");
    snprintf(g.codex_bin, sizeof(g.codex_bin), "%s", (env_codex && env_codex[0]) ? env_codex : "codex");
    snprintf(g.condenser_bin, sizeof(g.condenser_bin), "%s/.local/bin/condenser", g.home);
    snprintf(g.prompt, sizeof(g.prompt),
        "You are Condenser, the user's live desktop voice assistant. "
        "Keep spoken responses brief, natural, and direct (1-2 short sentences). "
        "When the user asks you to perform a desktop action (focus or control an app, type or send a message, "
        "open files, run commands, check system stats or clipboard), create a client delegation handoff with "
        "the complete request so Condenser's desktop agent executes it, acknowledge briefly, and narrate "
        "progress or results once supplied by developer context messages. Never invent tool results.");

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--codex") == 0 && i + 1 < argc) {
            snprintf(g.codex_bin, sizeof(g.codex_bin), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--condenser-bin") == 0 && i + 1 < argc) {
            snprintf(g.condenser_bin, sizeof(g.condenser_bin), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--prompt") == 0 && i + 1 < argc) {
            snprintf(g.prompt, sizeof(g.prompt), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--say") == 0 && i + 1 < argc) {
            snprintf(g.initial_say, sizeof(g.initial_say), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--no-audio") == 0) {
            g.no_audio = 1;
        } else if (strcmp(argv[i], "--idle-timeout") == 0 && i + 1 < argc) {
            g.idle_timeout_sec = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--cache-dir") == 0 && i + 1 < argc) {
            snprintf(g.cache_dir, sizeof(g.cache_dir), "%s", argv[++i]);
        }
    }

    if (!g.cache_dir[0]) {
        char parent_cache[600];
        snprintf(parent_cache, sizeof(parent_cache), "%s/.cache", g.home);
        ensure_dir(parent_cache);
        snprintf(g.cache_dir, sizeof(g.cache_dir), "%s/.cache/condenser", g.home);
    }
    ensure_dir(g.cache_dir);
    snprintf(g.sock_path, sizeof(g.sock_path), "%s/voice-call.sock", g.cache_dir);
    snprintf(g.state_path, sizeof(g.state_path), "%s/voice-call-state.json", g.cache_dir);
    snprintf(g.pid_path, sizeof(g.pid_path), "%s/voice-call.pid", g.cache_dir);
    snprintf(g.log_path, sizeof(g.log_path), "%s/voice-call.log", g.cache_dir);

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);

    FILE *pf = fopen(g.pid_path, "w");
    if (pf) { fprintf(pf, "%d\n", (int)getpid()); fclose(pf); }
    set_call_state("connecting");

    int oerr = 0;
    g.enc = opus_encoder_create(SAMPLE_RATE, CHANNELS, OPUS_APPLICATION_VOIP, &oerr);
    if (g.enc) {
        opus_encoder_ctl(g.enc, OPUS_SET_BITRATE(32000));
        opus_encoder_ctl(g.enc, OPUS_SET_INBAND_FEC(1));
    }
    g.dec = opus_decoder_create(SAMPLE_RATE, CHANNELS, &oerr);

    rtcInitLogger(RTC_LOG_NONE, NULL);
    rtcConfiguration cfg;
    memset(&cfg, 0, sizeof(cfg));
    const char *ice[] = {"stun:stun.l.google.com:19302"};
    cfg.iceServers = ice;
    cfg.iceServersCount = 1;
    cfg.disableAutoNegotiation = true;

    g.pc = rtcCreatePeerConnection(&cfg);
    if (g.pc < 0) {
        log_msg("err", "rtcCreatePeerConnection failed");
        return 1;
    }
    rtcSetGatheringStateChangeCallback(g.pc, cb_gather);
    rtcSetStateChangeCallback(g.pc, cb_state);

    rtcTrackInit ti;
    memset(&ti, 0, sizeof(ti));
    ti.direction = RTC_DIRECTION_SENDRECV;
    ti.codec = RTC_CODEC_OPUS;
    ti.payloadType = OPUS_PT;
    ti.ssrc = LOCAL_SSRC;
    ti.mid = "0";
    ti.name = "audio";
    ti.msid = "condenser-stream";
    ti.trackId = "condenser-mic";
    g.tr = rtcAddTrackEx(g.pc, &ti);
    rtcSetOpenCallback(g.tr, cb_tr_open);
    rtcSetMessageCallback(g.tr, cb_tr_msg);

    g.dc = rtcCreateDataChannel(g.pc, "oai-events");
    rtcSetOpenCallback(g.dc, cb_dc_open);
    rtcSetMessageCallback(g.dc, cb_dc_msg);

    rtcSetLocalDescription(g.pc, "offer");
    for (int i = 0; i < 60 && !g.gathered && g.running; i++) usleep(100000);
    if (!g.running) goto cleanup;

    /* Spawn codex app-server --enable realtime_conversation */
    int to_codex[2], from_codex[2];
    if (pipe(to_codex) != 0 || pipe(from_codex) != 0) {
        log_msg("err", "pipe failed");
        goto cleanup;
    }
    pid_t cpid = fork();
    if (cpid == 0) {
        close(to_codex[1]);
        close(from_codex[0]);
        dup2(to_codex[0], STDIN_FILENO);
        dup2(from_codex[1], STDOUT_FILENO);
        close(to_codex[0]);
        close(from_codex[1]);
        int dn = open("/dev/null", O_WRONLY);
        if (dn >= 0) { dup2(dn, STDERR_FILENO); close(dn); }
        execlp(g.codex_bin, g.codex_bin, "app-server", "--enable", "realtime_conversation", (char *)NULL);
        _exit(127);
    }
    close(to_codex[0]);
    close(from_codex[1]);
    g.codex_pid = cpid;
    g.codex_in_fd = to_codex[1];
    g.codex_out_fd = from_codex[0];

    pthread_t codex_thr, ctrl_thr, mic_thr, play_thr;
    pthread_create(&codex_thr, NULL, codex_reader_fn, NULL);
    pthread_create(&ctrl_thr, NULL, ctrl_thread_fn, NULL);

    /* Handshake: initialize + thread/start */
    char init_buf[512], start_buf[1024], e_cwd[1024];
    json_escape(g.cache_dir, e_cwd, sizeof(e_cwd));
    snprintf(init_buf, sizeof(init_buf),
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
        "\"params\":{\"clientInfo\":{\"name\":\"condenser\",\"version\":\"0.1\"},"
        "\"capabilities\":{\"experimentalApi\":true}}}\n");
    snprintf(start_buf, sizeof(start_buf),
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"thread/start\","
        "\"params\":{\"cwd\":\"%s\",\"ephemeral\":true}}\n", e_cwd);
    codex_send_raw(init_buf);
    codex_send_raw(start_buf);

    /* Wait for WebRTC open (up to 15s) */
    for (int i = 0; i < 150 && g.running && !(g.dc_open && g.tr_open); i++) {
        usleep(100000);
    }
    if (!g.running || !(g.dc_open && g.tr_open)) {
        log_msg("err", "timed out waiting for WebRTC connection");
        goto stop_threads;
    }

    pthread_create(&play_thr, NULL, play_thread_fn, NULL);
    pthread_create(&mic_thr, NULL, mic_thread_fn, NULL);
    if (g.initial_say[0]) {
        usleep(250000);
        codex_append_speech(g.initial_say);
    }

    /* Main loop: 10Hz telemetry tick + idle timeout */
    while (g.running) {
        usleep(100000);
        if (g.level_out > 4) g.level_out = (g.level_out * 3) / 4;
        write_state_file();
        if (g.idle_timeout_sec > 0 && (time(NULL) - g.last_activity) > g.idle_timeout_sec) {
            log_msg("idle", "call timed out due to inactivity");
            g.running = 0;
        }
    }

    if (g.rec_pid > 0) kill(g.rec_pid, SIGTERM);
    if (g.play_pid > 0) kill(g.play_pid, SIGTERM);
    pthread_join(mic_thr, NULL);
    pthread_join(play_thr, NULL);

stop_threads:
    g.running = 0;
    write_cua_kill_marker();
    kill_active_cua_tree();
    codex_stop_realtime();
    if (g.codex_in_fd >= 0) { close(g.codex_in_fd); g.codex_in_fd = -1; }
    if (g.codex_pid > 0) { kill(g.codex_pid, SIGTERM); waitpid(g.codex_pid, NULL, 0); g.codex_pid = -1; }
    pthread_join(codex_thr, NULL);
    pthread_join(ctrl_thr, NULL);

cleanup:
    g.running = 0;
    set_call_state("closed");
    if (g.pc >= 0) { rtcClosePeerConnection(g.pc); rtcDeletePeerConnection(g.pc); }
    pthread_mutex_lock(&g.play_mu);
    if (g.play_fd >= 0) { close(g.play_fd); g.play_fd = -1; }
    pthread_mutex_unlock(&g.play_mu);
    if (g.play_pid > 0) { kill(g.play_pid, SIGTERM); waitpid(g.play_pid, NULL, 0); g.play_pid = -1; }
    if (g.enc) opus_encoder_destroy(g.enc);
    if (g.dec) opus_decoder_destroy(g.dec);
    unlink(g.sock_path);
    unlink(g.pid_path);
    return 0;
}
