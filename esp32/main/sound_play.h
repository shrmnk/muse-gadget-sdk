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
 * sound.play: Muse saves an MP3 on its VM and passes its path; the gadget
 * reads it over its own session (GET /fs/raw in Range requests, as
 * image_fetch.c reads pictures), decodes it to 16 kHz mono with the reply
 * decoder and plays it at the speaker's volume once the voice task is idle.
 */
#pragma once

#include "cJSON.h"
#include "noise_control.h"

#ifdef __cplusplus
extern "C" {
#endif

/* From on_ws_command() (the session task): starts the download and returns
 * {"_async": true}, or an error result. The result follows once the clip is
 * queued to play, with its length. */
cJSON *sound_play_command(cJSON *params, const char *request_id,
                          noise_ctrl_session_generation_t session_generation);

#ifdef __cplusplus
}
#endif
