# DLSS async-compute A/B testing

The experimental PSSR DLSS path uses a dedicated compute-only Vulkan queue when all
resources involved in an upscale were created for concurrent sharing between the
graphics and DLSS queue families.

## Select the execution path

The async path is enabled by default when the device and resources support it.

Set the following environment variable before starting Kyty to force the existing
in-graphics-queue NGX path:

```text
ASTROHYBRID_DLSS_ASYNC=0
```

Unset the variable (or set it to any value other than `0`) to allow async compute.

This switch changes only queue selection. It does not disable DLSS, change its quality
mode, or change the linear PSSR fallback. It is intended for controlled A/B comparisons
on the same GPU, driver, game scene, resolution, and DLSS model.

## Suggested benchmark procedure

1. Use a repeatable scene and keep resolution, frame cap, model, and graphics settings fixed.
2. Warm up the game and DLSS before collecting measurements.
3. Capture several runs with async enabled, then repeat with `ASTROHYBRID_DLSS_ASYNC=0`.
4. Compare median and tail frame times (P95/P99), not just average FPS.
5. In NVIDIA Nsight Systems, inspect graphics/compute queue overlap and CPU waits. In
   Nsight Graphics, inspect the DLSS pass and surrounding synchronization where supported.
6. Confirm the log reports either `asynchronous DLSS upscale` or the regular `DLSS upscale`
   path; some requests can still fall back because of queue-family or image-sharing limits.

## Interpretation

A compute-only queue is not proof of useful parallelism. The current implementation
publishes the input transitions on the graphics queue before NGX evaluation and makes the
next graphics submission wait for the compute timeline. This preserves resource ordering,
but may leave little independent graphics work to overlap with DLSS. The async path is a
win only if queue overlap reduces end-to-end frame time without introducing larger CPU
waits or worse frame-time variance.

Do not infer a performance improvement from queue utilization alone. Compare complete
frame times in the same workload.
