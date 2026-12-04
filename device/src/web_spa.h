#pragma once

// Dependency-free single-page web UI, served from flash at "/". The page body
// is the single source file src/web_spa.html. At build time
// tools/gen_web_spa.py compresses it and writes src/web_spa_generated.h with
// both the plain and gzip-compressed byte images. The page has no external
// requests: every style and script is inline, so it works on a phone on the
// device hotspot or LAN without a CDN.
//
// The PIN is kept in sessionStorage after a successful POST /api/pin/verify.
// Every API call carries X-Jukeslot-Pin. A 401 clears it and reopens the gate.
// A 403 with must_change opens the mandatory PIN change form.
#include "web_spa_generated.h"
