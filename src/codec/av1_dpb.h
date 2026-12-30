// SPDX-License-Identifier: MIT
//
// AV1 translator with an internal eight-slot DPB and adaptive 1-frame defer:
// pictures with a free reference slot or all-slot reset emit immediately. When
// all eight slots are still live (and film grain is not active), the picture is
// held for one frame so a pipelined successor's ref_frame_map names the exact
// evicted slot (single-completion, zero-replay fast path). If a client syncs,
// exports, reads, reuses, or destroys the held surface before a successor
// arrives, flush() submits it immediately with refresh=0 and transfers it to
// pending_ so the successor falls back cleanly to the 2-completion hidden
// install replay path without waiting.
//
// make_av1() remains the one-line rollback path to the former translator.

#pragma once

#include <memory>

extern "C" {
#include <va/va.h>
}

#include "translator.h"

namespace iris::codec {

// `hardware_grain` lets the rebuilt frame header carry the client's film
// grain parameters, which this firmware applies itself; the completion then
// holds the grained picture and the VA glue publishes it into
// current_display_picture. Off, the header asks for no grain and the glue
// blends it in software.
// `force_shown` rewrites client show_frame=0 pictures to show_frame=1 so
// firmware that skips CAPTURE/OPB pixel writes on hidden frames still
// populates the client's buffer for later show_existing_frame presentation.
// Hidden KEY_FRAMEs remain KEY_FRAMEs (every KEY_FRAME starts a sequence in
// AV1Dpb) to satisfy AV1 7.5, with all slots implicitly refreshed; when
// promoted, non-showable frames clear apply_grain so stale grain parameters are
// not emitted. Internal DPB install replay frames remain hidden.
// Two-completion install units in general (including under force_shown) expect
// timestamp-preserving error completions from the kernel (0004/0009).
std::unique_ptr<Translator> make_av1_dpb(
    VAProfile profile, bool hardware_grain = false, bool force_shown = false);

} // namespace iris::codec
