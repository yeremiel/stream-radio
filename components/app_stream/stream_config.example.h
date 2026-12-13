// SPDX-License-Identifier: Apache-2.0
// Copy to stream_config.local.h (git-ignored) and set the base URL of your stream server.
// The URL is private to you: never commit it, log it or show it in the UI.
//
// The player requests "<base>/stream/<ID>.aac": one continuous AAC (ADTS) stream per ID.
#pragma once

#define STREAM_BASE_URL "https://stream.example.invalid"

// Optional: if your server requires a token, it is sent as "Authorization: Bearer <token>".
// It is compiled into the firmware, so do not share build outputs. Never commit or log it.
// #define STREAM_TOKEN "your-token"
