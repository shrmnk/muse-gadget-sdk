/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * sound.play (sound_play.h). Logs on link.sound: sizes and timings, never the
 * audio. One sound at a time: a second call while one downloads is refused,
 * and the voice task holds at most one decoded clip waiting to play.
 */

#include "sound_play.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#if CONFIG_MUSE_HATCH

#include "muse_chat.h"
#include "muse_settings.h"
#include "muse_voice.h"
#include "vm_file_path.h"

#define TAG "link.sound"
#define SOUND_MAX_BYTES (512 * 1024)        /* the MP3: about 30 s at 128 kb/s */
#define SOUND_RATE 16000                    /* the decoder's output, mono */
#define SOUND_MAX_S 30                      /* decoded: 960 KB of PSRAM at most */
#define SOUND_PATH_MAX 255
#define SOUND_TIMEOUT_US (45 * 1000000LL)   /* the whole download */
#define SOUND_POLL_MS 20
#define SOUND_TASK_STACK 6144               /* the decoder runs on its own PSRAM-stacked task */

typedef struct {
    noise_ctrl_session_generation_t generation;
    char request_id[96];
    char path[SOUND_PATH_MAX + 1];
} job_t;

/* The reply to the one GET in flight, written on the session task. Frames of
 * an earlier request carry an older generation and are dropped. */
static struct {
    SemaphoreHandle_t lock;
    uint32_t gen;
    uint8_t *buf;
    size_t cap, len;
    int status;
    bool done, complete, too_large;
} s_rx;

static volatile bool s_busy;

static cJSON *error_result(const char *code, const char *message)
{
    cJSON *result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "ok", false);
    cJSON *error = cJSON_AddObjectToObject(result, "error");
    cJSON_AddStringToObject(error, "code", code);
    cJSON_AddStringToObject(error, "message", message);
    return result;
}

static void on_frame(void *ctx, int status, const uint8_t *data, size_t len, bool end)
{
    xSemaphoreTake(s_rx.lock, portMAX_DELAY);
    if ((uint32_t)(uintptr_t)ctx == s_rx.gen && !s_rx.done) {
        if (status) s_rx.status = status;
        bool ok = true;
        /* Only a 206's body is the range, or a 200's the whole file. */
        if (len && (s_rx.status == 200 || s_rx.status == 206)) {
            if (len > s_rx.cap - s_rx.len) {
                s_rx.too_large = true;
                ok = false;
            } else {
                memcpy(s_rx.buf + s_rx.len, data, len);
                s_rx.len += len;
            }
        }
        s_rx.complete = end && status >= 0 && ok;
        s_rx.done = end || status < 0 || !ok;
    }
    xSemaphoreGive(s_rx.lock);
}

/* GETs [off, off + want) of url into buf. The bytes it got (0 past the end),
 * or -1 with *why. */
static long get_range(const char *url, size_t off, uint8_t *buf, size_t want, int64_t deadline_us,
                      int *status_out, const char **why)
{
    char range[48];
    snprintf(range, sizeof(range), "bytes=%u-%u", (unsigned)off, (unsigned)(off + want - 1));
    const char *headers[] = { "Range", range, NULL };
    xSemaphoreTake(s_rx.lock, portMAX_DELAY);
    uint32_t token = ++s_rx.gen;
    s_rx.buf = buf;
    s_rx.cap = want;
    s_rx.len = 0;
    s_rx.status = 0;
    s_rx.done = s_rx.complete = s_rx.too_large = false;
    xSemaphoreGive(s_rx.lock);

    int64_t id = noise_ctrl_req_open("GET", url, headers, true, on_frame, (void *)(uintptr_t)token);
    bool timed_out = false;
    while (id) {
        xSemaphoreTake(s_rx.lock, portMAX_DELAY);
        bool done = s_rx.done;
        xSemaphoreGive(s_rx.lock);
        if (done) break;
        if (esp_timer_get_time() >= deadline_us) {
            timed_out = true;
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(SOUND_POLL_MS));
    }

    xSemaphoreTake(s_rx.lock, portMAX_DELAY);
    s_rx.gen++;   /* drop anything still to come for this request */
    s_rx.buf = NULL;
    size_t len = s_rx.len;
    int status = s_rx.status;
    bool complete = s_rx.complete, too_large = s_rx.too_large;
    xSemaphoreGive(s_rx.lock);
    if (id && !complete) noise_ctrl_req_cancel(id);
    *status_out = status;

    if (!id) {
        *why = "could not send the request to the VM";
    } else if (timed_out) {
        *why = "the download timed out";
    } else if (too_large) {
        *why = "the VM ignored Range and sent more than was asked for";
    } else if (!complete) {
        *why = status == NOISE_CTRL_REQ_TOO_LARGE ? "the VM sent a frame too large for this board"
                                                  : "the VM connection dropped";
    } else if (status == 416) {
        return 0;   /* starts at the end: an empty file, or the last range was full */
    } else if (status == 404) {
        *why = "no such file on this VM: check the path";
    } else if (status != 206 && !(status == 200 && off == 0)) {
        *why = "the VM didn't send the file";
    } else {
        return (long)len;
    }
    return -1;
}

static void run(void *arg)
{
    job_t *job = arg;
    int64_t t0 = esp_timer_get_time();
    cJSON *result = NULL;
    uint8_t *mp3 = heap_caps_malloc(SOUND_MAX_BYTES, MALLOC_CAP_SPIRAM);
    char *url = vm_file_request_path(job->path);
    size_t len = 0, chunk = noise_ctrl_req_max_body();
    int status = 0;
    const char *why = NULL;

    if (!mp3 || !url || !chunk) {
        result = error_result("out_of_memory", "the gadget couldn't allocate the download");
        goto done;
    }
    for (;;) {
        size_t want = chunk < SOUND_MAX_BYTES - len ? chunk : SOUND_MAX_BYTES - len;
        if (!want) {
            result = error_result("too_large", "the MP3 is over 512 KB: make it shorter or lower its bitrate");
            goto done;
        }
        long got = get_range(url, len, mp3 + len, want, t0 + SOUND_TIMEOUT_US, &status, &why);
        if (got < 0) {
            ESP_LOGW(TAG, "download failed at %u: status %d (%s)", (unsigned)len, status, why);
            result = error_result(status == 404 ? "not_found" : "download_failed", why);
            goto done;
        }
        len += (size_t)got;
        if (status == 200 || status == 416 || (size_t)got < want) break;
    }
    int download_ms = (int)((esp_timer_get_time() - t0) / 1000);
    if (!len) {
        result = error_result("empty", "the file is empty");
        goto done;
    }

    int16_t *pcm = NULL;
    size_t frames = muse_chat_mp3_decode(mp3, len, (size_t)SOUND_RATE * SOUND_MAX_S, &pcm);
    free(mp3);
    mp3 = NULL;
    if (!frames) {
        free(pcm);
        result = error_result("not_mp3", "it couldn't be decoded as MP3: save an MP3 file (mono or stereo, any bitrate)");
        goto done;
    }
    bool truncated = frames >= (size_t)SOUND_RATE * SOUND_MAX_S;
    if (!muse_voice_request_clip(pcm, frames)) {
        free(pcm);
        result = error_result("busy", "another sound is still waiting to play: try again in a moment");
        goto done;
    }
    int duration_ms = (int)(frames * 1000 / SOUND_RATE);
    ESP_LOGI(TAG, "queued: %u bytes of MP3 -> %d ms of sound%s (download %d ms)", (unsigned)len, duration_ms,
             truncated ? ", cut at 30 s" : "", download_ms);
    result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "ok", true);
    cJSON *payload = cJSON_AddObjectToObject(result, "payload");
    cJSON_AddNumberToObject(payload, "duration_ms", duration_ms);
    cJSON_AddNumberToObject(payload, "bytes", (double)len);
    cJSON_AddNumberToObject(payload, "download_ms", download_ms);
    cJSON_AddBoolToObject(payload, "truncated", truncated);

done:
    free(mp3);
    free(url);
    if (job->generation) {
        noise_ctrl_send_command_result(job->generation, job->request_id, result);
    } else {
        cJSON_Delete(result);
    }
    free(job);
    s_busy = false;
    vTaskDelete(NULL);
}

cJSON *sound_play_command(cJSON *params, const char *request_id,
                          noise_ctrl_session_generation_t session_generation)
{
    const char *path = cJSON_GetStringValue(cJSON_GetObjectItem(params, "path"));
    if (!path || !path[0]) {
        return error_result("bad_params", "path is required: the MP3's path on this VM, e.g. workspace/chime.mp3");
    }
    if (strlen(path) > SOUND_PATH_MAX) {
        return error_result("bad_params", "path is too long: 255 characters at most");
    }
    if (strstr(path, "..")) {
        return error_result("bad_params", "path must not contain ..");
    }
    if (!muse_settings_speaker_on()) {
        return error_result("muted", "the speaker is muted on the gadget (its speaker button): ask the user to unmute it");
    }
    if (s_busy) {
        return error_result("busy", "a sound is still downloading: try again in a moment");
    }
    if (!s_rx.lock && !(s_rx.lock = xSemaphoreCreateMutex())) {
        return error_result("out_of_memory", "the gadget couldn't allocate the download");
    }
    job_t *job = calloc(1, sizeof(*job));
    if (!job) {
        return error_result("out_of_memory", "the gadget couldn't allocate the download");
    }
    job->generation = session_generation;
    if (request_id) strncpy(job->request_id, request_id, sizeof(job->request_id) - 1);
    strncpy(job->path, path, sizeof(job->path) - 1);
    s_busy = true;
    if (xTaskCreate(run, "sound_play", SOUND_TASK_STACK, job, 4, NULL) != pdPASS) {
        s_busy = false;
        free(job);
        return error_result("out_of_memory", "the gadget couldn't start the download");
    }
    ESP_LOGI(TAG, "sound.play: %u-character path", (unsigned)strlen(path));
    cJSON *async = cJSON_CreateObject();
    cJSON_AddBoolToObject(async, "_async", true);
    return async;
}

#endif /* CONFIG_MUSE_HATCH */
