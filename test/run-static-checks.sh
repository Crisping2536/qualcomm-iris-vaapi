#!/bin/sh

# Everything that can be verified without a V4L2 device or a running browser.
# This is the entry point used by CI and the one to run before every commit.
#
# Hardware-dependent suites (iris-matrix.sh, iris-structure-matrix.sh,
# iris-hardware-suite.sh) and the runtime log analysers (iris-eos-check.sh,
# iris-ending-check.sh, iris-context-retirement-check.sh) are deliberately not
# invoked here: the first group needs the decoder node, the second needs a
# trace captured from a real playback.

set -eu

root=${1:-$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)}
test_dir="$root/test"
shader_dir="$root/src/iris/vpp/shaders"
# Host-only self-tests create small temporary fixtures and remove them on exit.
# Use TMPDIR (/tmp) by default so running checks never creates directories in $HOME.
: "${IRIS_TEST_SCRATCH_ROOT:=${TMPDIR:-/tmp}}"
export IRIS_TEST_SCRATCH_ROOT
mkdir -p "$IRIS_TEST_SCRATCH_ROOT"
failures=0

run() {
    name=$1
    shift
    if "$@"; then
        return 0
    fi
    echo "FAIL $name" >&2
    failures=$((failures + 1))
}

# A shell script that does not parse is a check that silently never ran. One
# of the trace checkers shipped broken for a while because a typo made it grep
# a path instead of a file, so parse every script we own on every run.
echo "== shell syntax"
for script in "$test_dir"/*.sh "$test_dir"/static/*.sh "$test_dir"/target/*.sh \
    "$test_dir"/target/vulkan-vpp/*.sh "$test_dir"/remote/*.sh "$shader_dir"/*.sh \
    "$root"/scripts/*.sh "$root"/packaging/kernel/*.sh; do
    [ -f "$script" ] || continue
    run "syntax $(basename "$script")" sh -n "$script"
done

echo "== VPP SPIR-V pin"
# Both Vulkan gates run only on the target (CI has no GPU), so the checked-in
# SPIR-V binaries in src/iris/vpp/shaders are pinned by hash here. A stale or hand-edited .spv must
# fail a host check rather than silently change what the target gate measures.
# SHA256SUMS lists copy.spv (flat read/write prereq), nv12_scale.spv (the
# nearest NV12 scale with crop and rotation), p010_scale.spv (the same map for
# P010), tonemap.spv (HDR10 P010 to SDR NV12) and overlay.spv (global-alpha
# compositing of two surfaces); sha256sum -c verifies every entry.
run vpp-spv-pin sh -c 'cd "$1" && sha256sum -c SHA256SUMS' sh "$shader_dir"
run vpp-spv-scale-pinned grep -Fq 'nv12_scale.spv' "$shader_dir/SHA256SUMS"
run vpp-spv-p010-pinned grep -Fq 'p010_scale.spv' "$shader_dir/SHA256SUMS"
run vpp-spv-tonemap-pinned grep -Fq 'tonemap.spv' "$shader_dir/SHA256SUMS"
run vpp-spv-overlay-pinned grep -Fq 'overlay.spv' "$shader_dir/SHA256SUMS"
# The scale gate must stay a per-pixel oracle, not a spot check: a stride or
# chroma-offset bug can otherwise hide behind a handful of sampled bytes.
run vpp-scale-pixel-oracle grep -Fq 'check_pixels(src, dst, &g)' "$test_dir/target/vulkan-vpp/scale_probe.c"
# The probe is shared by both kernels and both gates; a rename or a moved
# helper would leave a gate compiling nothing.
run vpp-p010-gate-uses-probe grep -Fq 'scale_probe.c' "$test_dir/target/vulkan-vpp/p010_scale_gate.sh"
run vpp-rotate-gate-uses-driver grep -Fq 'transpose_vaapi' "$test_dir/target/vulkan-vpp/transpose_vaapi_gate.sh"
# The bilinear method is advertised in the pipeline caps, so both scale gates
# have to measure it: the blend against its model, and the two invariants that
# hold whatever the ratio is.
for gate in nv12_scale_gate p010_scale_gate; do
    run "vpp-$gate-bilinear" grep -Fq -- '--interp 1' "$test_dir/target/vulkan-vpp/$gate.sh"
    run "vpp-$gate-bilinear-constant" grep -Fq -- '--constant' "$test_dir/target/vulkan-vpp/$gate.sh"
done
# The driver maps the client's filter_flags onto the kernel's methods. All
# three are accepted and the caps name the best of them; a method the caps name
# without a kernel would be over-advertising.
run vpp-bilinear-accepted grep -Fq 'VA_FILTER_INTERPOLATION_BILINEAR' "$root/src/va/picture.cc"
run vpp-advanced-accepted grep -Fq 'VA_FILTER_INTERPOLATION_ADVANCED' "$root/src/va/picture.cc"
run vpp-advanced-advertised grep -Fq 'VA_FILTER_INTERPOLATION_ADVANCED' "$root/src/va/vpp.cc"
# Advanced is a real kernel (the area average on a downscale, the cubic on an
# upscale), so the gate has to prove it runs and that it differs from bilinear.
run vpp-advanced-gate grep -Fq -- '--interp=advanced' "$test_dir/target/vulkan-vpp/crop_vaapi_gate.sh"
run vpp-advanced-differs grep -Fq 'advanced and bilinear produced the same frame' \
    "$test_dir/target/vulkan-vpp/crop_vaapi_gate.sh"
# The tone mapper has no byte-exact reference, so the gate's verdict is the
# probe's own model; a gate that stopped comparing, or a probe whose model went
# missing, would leave the kernel unmeasured.
run vpp-tonemap-gate-uses-probe grep -Fq 'iris-va-vpp-probe' "$test_dir/target/vulkan-vpp/tonemap_gate.sh"
run vpp-tonemap-oracle grep -Fq 'expected_sdr' "$test_dir/target/iris-va-vpp-probe.cc"
run vpp-tonemap-refusals grep -Fq -- '--source-nv12' "$test_dir/target/vulkan-vpp/tonemap_gate.sh"
# The composite has an exact reference, so the gate compares both endpoint
# frames byte for byte as well as the model. Losing either comparison would
# let a kernel that ignored the alpha pass on a loose tolerance alone.
run vpp-overlay-gate-uses-probe grep -Fq 'iris-va-vpp-probe' "$test_dir/target/vulkan-vpp/overlay_gate.sh"
# The probe's model composites one layer at a time onto the pixels the
# previous one left, which is what makes a stack correct; a model that reset
# to the main frame each time would pass every single-layer case and be wrong
# for every stack.
run vpp-overlay-oracle grep -Fq 'apply_composite' "$test_dir/target/iris-va-vpp-probe.cc"
run vpp-overlay-layers grep -Fq -- '--layers=' "$test_dir/target/vulkan-vpp/overlay_gate.sh"
run vpp-overlay-endpoints grep -Fq 'alpha 0 did not reproduce the main frame' \
    "$test_dir/target/vulkan-vpp/overlay_gate.sh"
run vpp-overlay-refusals grep -Fq -- '--premultiplied' "$test_dir/target/vulkan-vpp/overlay_gate.sh"
# The rotation map is the one piece of the kernel a host can check: it mirrors
# scale_probe.c's coordinates and compares them with FFmpeg's software filters,
# so a swapped axis fails here instead of on the target as a pixel mismatch.
run vpp-rotation-model python3 "$test_dir/static/rotation_model_check.py"
# The driver embeds the shader, so the array in src/ is a second copy of the
# pinned binary. Regenerate it from the .spv and require an identical file; a
# hand edit here would ship a kernel no gate ever measured.
run vpp-spv-header sh -c 'python3 "$1" "$2" | cmp -s - "$3"' sh \
    "$shader_dir/spv-to-header.py" "$shader_dir/nv12_scale.spv" \
    "$root/src/iris/vpp/nv12_scale_spv.h"
run vpp-spv-p010-header sh -c 'python3 "$1" "$2" | cmp -s - "$3"' sh \
    "$shader_dir/spv-to-header.py" "$shader_dir/p010_scale.spv" \
    "$root/src/iris/vpp/p010_scale_spv.h"
run vpp-spv-tonemap-header sh -c 'python3 "$1" "$2" | cmp -s - "$3"' sh \
    "$shader_dir/spv-to-header.py" "$shader_dir/tonemap.spv" \
    "$root/src/iris/vpp/tonemap_spv.h"
run vpp-spv-overlay-header sh -c 'python3 "$1" "$2" | cmp -s - "$3"' sh \
    "$shader_dir/spv-to-header.py" "$shader_dir/overlay.spv" \
    "$root/src/iris/vpp/overlay_spv.h"
run vpp-spv-overlay-rgb-header sh -c 'python3 "$1" "$2" | cmp -s - "$3"' sh \
    "$shader_dir/spv-to-header.py" "$shader_dir/overlay_rgb.spv" \
    "$root/src/iris/vpp/overlay_rgb_spv.h"

echo "== remote gate command transport"
# The guard backgrounds its child. A `sh -s` child fed by a heredoc reads
# /dev/null in a non-interactive shell, so the command never runs while the
# guard still reports exit 0 -- a run record that proves nothing. gate.sh must
# land the command in a per-run file and read it by path.
run gate-command-file grep -Fq 'remote_cmd' "$test_dir/remote/gate.sh"
run gate-no-stdin-child sh -c '! grep -Fq "guard.sh -- sh -s" "$1"' sh "$test_dir/remote/gate.sh"
# A run record that always hashes the installed package lies whenever a gate
# names a build tree with LIBVA_DRIVERS_PATH. Both the override path and the
# installed hash have to be in the identity the summary.json consumes.
run gate-resolved-driver grep -Fq 'driver_override' "$test_dir/remote/gate.sh"
run gate-installed-driver grep -Fq 'installed_driver=' "$test_dir/remote/gate.sh"
run gate-driver-path grep -Fq 'driver_path=' "$test_dir/remote/gate.sh"
# The override travels inside single quotes over ssh, where `~` does not
# expand; a relative or tilde path would be recorded as "missing" instead of
# the driver actually used. Require an absolute path.
run gate-driver-absolute grep -Fq 'LIBVA_DRIVERS_PATH must be absolute' "$test_dir/remote/gate.sh"

echo "== python syntax"
for script in "$test_dir"/static/*.py "$test_dir"/target/*.py "$test_dir"/remote/*.py "$shader_dir"/*.py; do
    [ -f "$script" ] || continue
    run "syntax $(basename "$script")" python3 -m py_compile "$script"
done

echo "== node resolution invariants"
node_lib="$root/scripts/lib/iris-node.sh"
run node-lib-syntax sh -n "$node_lib"
run node-lib-dynamic-node grep -Fq 'iris_driver' "$node_lib"
run node-lib-no-fixed-node sh -c '! grep -Eq "/dev/video[0-9]+" "$1"' sh "$node_lib"
run node-lib-refuses-guess grep -Fq 'refusing a fixed-node fallback' "$node_lib"
# The rule is one file. Both diagnostics must source it rather than carrying
# a second copy, and neither may name a node by number.
for helper in "$root"/scripts/iris-device-check.sh "$root"/scripts/iris-verify.sh; do
    run "no-fixed-node $(basename "$helper")" sh -c \
        '! grep -Eq "/dev/video[0-9]+" "$1"' sh "$helper"
    run "sources-node-rule $(basename "$helper")" grep -Fq 'iris-node.sh' "$helper"
done
# The browser launcher and its desktop entry are gone: the driver needs no
# wrapper, because libva resolves it through the msm_drv_video.so alias and a
# client keeps its own profile. Reintroducing either must fail here.
run no-browser-launcher sh -c '! test -e "$1"' sh "$root/scripts/iris-vaapi-browser"
run no-desktop-entry sh -c '! ls "$1"/*.desktop >/dev/null 2>&1' sh "$root/data"
# Chrome must not be given a video-decoder feature override anywhere we ship:
# on Chrome 151 forcing AcceleratedVideoDecodeLinuxZeroCopyGL off made the
# pipeline build VaapiVideoDecoder, hit the ImageProcessor path and fall back
# to software. With no launcher there is no place for one to hide, so assert
# it across the whole shipped tree.
run no-video-feature-override sh -c \
    '! grep -rFq -- "AcceleratedVideoDecode" "$1/scripts" "$1/data"' sh "$root"
run iris-node-check sh "$test_dir/static/iris-node-check.sh" "$root"

echo "== source invariants"
run iris-source-invariants sh "$test_dir/static/iris-source-invariants.sh" "$root"
run iris-layering-check sh "$test_dir/static/iris-layering-check.sh" "$root"
run iris-env-doc-check sh "$test_dir/static/iris-env-doc-check.sh" "$root"
run iris-codec-matrix-check sh "$test_dir/static/iris-codec-matrix-check.sh" "$root"
run iris-trace-vocab-check python3 -I "$test_dir/static/iris-trace-vocab-check.py" "$root"
run iris-va-vtable-surface python3 -I "$test_dir/static/iris-va-vtable-surface-check.py" "$root"
run iris-experiment-guard-self-test sh "$test_dir/static/iris-experiment-guard-self-test.sh" "$root"
run iris-eos-check-self-test sh "$test_dir/static/iris-eos-check-self-test.sh" "$root"
run iris-clip-trace-check-self-test sh "$test_dir/static/iris-clip-trace-check-self-test.sh" "$root"
run iris-gate-output-self-test sh "$test_dir/static/iris-gate-output-self-test.sh" "$root"
run av1-install-tu-roundtrip sh "$test_dir/static/av1-install-tu-roundtrip.sh" "$root"
run av1-dpb-oracle sh "$test_dir/static/av1-dpb-oracle.sh" "$root"
run iris-setup-path-check sh "$test_dir/static/iris-setup-path-check.sh" "$root"
run iris-packaging-check sh "$test_dir/static/iris-packaging-check.sh" "$root"
run iris-spec-selfobsolete-check sh "$test_dir/static/iris-spec-selfobsolete-check.sh" --self-test "$root"
run iris-make-dist-check sh "$test_dir/static/iris-make-dist-check.sh" "$root"
run iris-kernel-patch-check sh "$test_dir/static/iris-kernel-patch-check.sh" "$root"
run iris-install-manifest-check sh "$test_dir/static/iris-install-manifest-check.sh" "$root"
run provenance-python-syntax python3 -c \
    'import ast, pathlib, sys; ast.parse(pathlib.Path(sys.argv[1]).read_text())' \
    "$test_dir/remote/provenance.py"
for helper in cdp; do
    run "$helper-python-syntax" python3 -c \
        'import ast, pathlib, sys; ast.parse(pathlib.Path(sys.argv[1]).read_text())' \
        "$test_dir/remote/$helper.py"
done
run provenance-self-test sh "$test_dir/static/provenance-self-test.sh" "$root"

if [ "$failures" -ne 0 ]; then
    printf 'FAIL static checks: %d failing\n' "$failures" >&2
    exit 1
fi
echo "PASS static checks"
