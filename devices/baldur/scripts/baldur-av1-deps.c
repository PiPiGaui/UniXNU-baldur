// SPDX-License-Identifier: BSD-2-Clause-Patent
// Inspect a non-fragmented MP4 and optionally write a new copy.
// clang -std=c11 -Wall -Wextra -O2 baldur-av1-deps.c -o baldur-av1-deps
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct { uint8_t *p; size_t n; } Span;
static unsigned tracks;
static size_t changed, candidates, samples;

static void fail(const char *detail)
{
    fprintf(stderr, "baldur-av1-deps: %s\n", detail);
    exit(1);
}

static uint32_t word(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static uint64_t wide(const uint8_t *p)
{
    return (uint64_t)word(p) << 32 | word(p + 4);
}

// Consume siblings up to and including the requested box.
static Span take(Span *parent, const char *type)
{
    while (parent->n) {
        uint8_t *p = parent->p;
        if (parent->n < 8) fail("short box header");
        uint64_t size = word(p);
        size_t header = 8;
        if (size == 1) {
            if (parent->n < 16) fail("short extended header");
            size = wide(p + 8);
            header = 16;
        } else if (!size) size = parent->n;
        if (size < header || size > parent->n) fail("invalid box size");
        parent->p += size;
        parent->n -= size;
        if (!memcmp(p + 4, type, 4)) return (Span){p + header, size - header};
    }
    return (Span){0};
}

static Span box(Span parent, const char *type) { return take(&parent, type); }

static uint32_t count(Span t, unsigned stride)
{
    if (t.n < 8 || word(t.p) || (t.n - 8) % stride ||
        word(t.p + 4) != (t.n - 8) / stride) fail("invalid sample table");
    return word(t.p + 4);
}

// A sample can contain several hidden references before its displayed frame.
// A disposable last frame alone does not make the entire sample disposable.
static unsigned frames(const uint8_t *p, const uint8_t *end)
{
    unsigned n = 0;
    while (p < end) {
        unsigned h = *p++, type = (h >> 3) & 15;
        if ((h & 0x83) != 2) fail("expected size-delimited AV1 OBUs");
        if (h & 4) {
            if (p == end) fail("short OBU extension");
            ++p;
        }
        uint64_t length = 0;
        for (unsigned shift = 0; ; shift += 7) {
            if (p == end || shift >= 56) fail("bad OBU size");
            uint8_t b = *p++;
            length |= (uint64_t)(b & 127) << shift;
            if (!(b & 128)) break;
        }
        if (length > (uint64_t)(end - p)) fail("short OBU payload");
        if (type == 3 || type == 6) {
            if (!length) fail("empty frame header");
            ++n;
        }
        p += length;
    }
    return n;
}

static void inspect(Span file, Span stbl)
{
    Span sd = box(stbl, "stsd");
    if (sd.n < 16 || memcmp(sd.p + 12, "av01", 4)) return;
    if (word(sd.p + 4) != 1) fail("multiple AV1 sample descriptions");
    ++tracks;
    Span dep = box(stbl, "sdtp");
    if (!dep.p) return;
    Span sz = box(stbl, "stsz"), sc = box(stbl, "stsc"), co = box(stbl, "stco");
    unsigned width = 4;
    if (!co.p) { co = box(stbl, "co64"); width = 8; }
    if (sz.n < 12 || word(sz.p) || word(sz.p + 4)) fail("expected variable sample sizes");
    uint32_t total = word(sz.p + 8), runs = count(sc, 12), chunks = count(co, width);
    if (sz.n != 12 + 4ULL * total || dep.n != 4ULL + total || word(dep.p) ||
        !runs || !chunks || word(sc.p + 8) != 1) fail("inconsistent sample tables");
    Span rest = file, data = take(&rest, "mdat");
    if (!data.p || take(&rest, "mdat").p) fail("expected one media data box");
    uint64_t first = data.p - file.p, last = first + data.n;
    uint32_t index = 0, run = 0;
    for (uint64_t chunk = 1; chunk <= chunks; ++chunk) {
        const uint8_t *row = sc.p + 8 + 12ULL * run;
        if (run + 1 < runs && word(row + 12) == chunk) { ++run; row += 12; }
        uint32_t num = word(row + 4);
        if (!num || num > total - index || word(row + 8) != 1) fail("invalid chunk run");
        const uint8_t *entry = co.p + 8 + width * (chunk - 1);
        uint64_t off = width == 8 ? wide(entry) : word(entry);
        for (uint32_t k = 0; k < num; ++k, ++index) {
            uint32_t bytes = word(sz.p + 12 + 4ULL * index);
            if (off < first || off > last || !bytes || bytes > last - off)
                fail("sample outside media data");
            uint8_t *flags = dep.p + 4 + index;
            if ((*flags & 12) == 8) {
                ++candidates;
                if (frames(file.p + off, file.p + off + bytes) > 1) {
                    *flags &= (uint8_t)~12u; // sample_is_depended_on = unknown
                    ++changed;
                }
            }
            off += bytes;
        }
    }
    if (index != total || run + 1 != runs) fail("incomplete sample mapping");
    samples += total;
}

int main(int argc, char **argv)
{
    if (argc < 2 || argc > 3) {
        fprintf(stderr, "usage: baldur-av1-deps input.mp4 [new-output.mp4]\n");
        return 2;
    }
    int fd = open(argv[1], O_RDONLY);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 8 ||
        (uintmax_t)st.st_size > SIZE_MAX) fail("invalid input file");
    Span file = {mmap(NULL, st.st_size, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0),
                 (size_t)st.st_size};
    close(fd);
    if (file.p == MAP_FAILED) fail("cannot map input");
    Span moov = box(file, "moov"), track;
    if (box(moov, "mvex").p || box(file, "moof").p) fail("fragmented MP4 unsupported");
    while ((track = take(&moov, "trak")).p)
        inspect(file, box(box(box(track, "mdia"), "minf"), "stbl"));
    if (!tracks) fail("no unencrypted av01 track");
    printf("tracks=%u samples_with_sdtp=%zu disposable=%zu multi_frame=%zu\n",
           tracks, samples, candidates, changed);
    if (argc == 3 && changed) {
        int out = open(argv[2], O_CREAT | O_EXCL | O_WRONLY, 0644);
        if (out < 0) { perror(argv[2]); return 1; }
        size_t pos = 0;
        while (pos < file.n) {
            size_t n = file.n - pos;
            ssize_t done = write(out, file.p + pos, n > 8388608 ? 8388608 : n);
            if (done < 0 && errno == EINTR) continue;
            if (done <= 0) break;
            pos += done;
        }
        if (close(out) || pos != file.n) {
            unlink(argv[2]);
            fail("incomplete output");
        }
        printf("wrote=%zu\n", pos);
    } else if (argc == 3) puts("no changes, no output written");
    munmap(file.p, file.n);
    return 0;
}
