// SPDX-License-Identifier: Apache-2.0
// Copy to stream_config.local.h (git-ignored) and set the base URL of your stream server.
// The URL is private to you: never commit it, log it or show it in the UI.
//
// The player requests "<base>/stream/<ID>.aac": one continuous AAC (ADTS) stream per ID.
#pragma once

#define STREAM_BASE_URL "https://stream.example.invalid"
