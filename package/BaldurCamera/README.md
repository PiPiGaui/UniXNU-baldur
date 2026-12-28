# Y700 front camera

The tested path uses GC08A8 internal colour bars, 3264×2448 packed RAW10, CSIPHY2, CSID Lite 1 and VFE Lite 1. It converts every buffer to 640×480 YUY2. The sensor generates the pattern. No live scene or synthetic fallback image is used. The path does not register a camera in AVFoundation.

Build from `package/BaldurCamera` on an arm64 Mac.

```sh
clang -arch arm64 -Wall -Wextra -Werror -O2 tools/baldur-cam.c \
  -framework CoreFoundation -framework CoreMedia -framework CoreVideo -o baldur-cam
codesign -s - -f baldur-cam
```

Run `sudo /Library/UniXNU/baldur-cam --frames 320` on the tablet to capture 320 consecutive test frames in one sensor session. The range is 2 through 900. Omitting `--frames` selects 32 and uses the original request format.

The client creates independent Core Video pixel buffers and Core Media samples. It checks every active row using the returned stride and prints the bar centres and timestamps to stderr. Nothing is saved by default. The optional `--stdout` switch sends tightly packed YUY2 to a pipe or file. Always check the exit code before using any output.

The ABI in `BaldurCamFrame.h` uses two concurrent calls to `hw.baldur_cam_yuy2`. A writer submits a nonzero session number and index zero, with no output pointer, and waits for completion including sensor shutdown. A reader uses the same session number and requests indices 1 through the selected count in order. A `BaldurCamStart` specifies the count. The shorter `BaldurCamRequest` still starts a 32-frame session and remains the format for every read. The timestamp is the host observation of CSID completion in Mach absolute ticks, before conversion. For N frames the client measures N−1 intervals, excluding setup and teardown.

The reader copies a converted frame while holding the queue lock and releases the lock before copying to userspace. Neither call retains a DMA buffer on behalf of the application. If all four slots contain unread frames, capture stops before the next slot can be overwritten. The normal shutdown path drains hardware and detaches DMA mappings. The writer reports `EOVERFLOW` on a clean overrun. A reader that returns after teardown may see `ENOENT`. After a successful capture the writer waits up to 500 ms for the final read. Both calls must succeed.

SPDX-License-Identifier: BSD-2-Clause-Patent
