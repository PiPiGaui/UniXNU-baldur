# Y700 front camera

The tested path uses GC08A8 internal colour bars, 3264×2448 packed RAW10, CSIPHY2, CSID Lite 1 and VFE Lite 1. It converts every buffer to 640×480 YUY2. The sensor generates the pattern. No live scene or synthetic fallback image is used. The path does not register a camera in AVFoundation.

Build from `package/BaldurCamera` on an arm64 Mac.

```sh
clang -arch arm64 -Wall -Wextra -Werror -O2 tools/baldur-cam.c \
  -framework CoreFoundation -framework CoreMedia -framework CoreVideo -o baldur-cam
codesign -s - -f baldur-cam
```

Run `sudo /Library/UniXNU/baldur-cam` on the tablet. It requests a 32-frame burst and creates independent Core Video pixel buffers and Core Media samples. It checks every active row using the returned stride and prints the bar centres and timestamps to stderr. Nothing is saved by default. The optional `--stdout` switch sends tightly packed YUY2 to a pipe or file. Check the exit code before using any output. A slow consumer can overrun the four-slot queue.

The ABI in `BaldurCamFrame.h` uses two concurrent calls to `hw.baldur_cam_yuy2`. A writer submits a nonzero session number and index zero, with no output pointer, and waits for the whole operation including sensor shutdown. A reader uses the same session number and frame indices 1 through 32 in order. The timestamp is the host observation of the CSID completion in Mach absolute ticks. It precedes conversion and has no relation to exposure start. Rates use the 31 intervals between completions, excluding setup and teardown.

The reader copies a converted frame while holding the queue lock and releases it before copying to userspace. Neither the writer nor the reader retains a DMA buffer on behalf of the application. Index mismatches and overwritten frames fail explicitly. After hardware teardown, the writer waits at most 500 ms for the last frame to be consumed and then releases its queue. Both calls must succeed.

SPDX-License-Identifier: BSD-2-Clause-Patent
