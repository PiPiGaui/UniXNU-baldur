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

#include "baldur-av1-deps.h"

typedef struct { uint8_t *p; size_t n; const char **error; } Span;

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
    while (parent->n && !*parent->error) {
        uint8_t *p = parent->p;
        if (parent->n < 8) { *parent->error = "short box header"; break; }
        uint64_t size = word(p);
        size_t header = 8;
        if (size == 1) {
            if (parent->n < 16) { *parent->error = "short extended header"; break; }
            size = wide(p + 8);
            header = 16;
        } else if (!size) size = parent->n;
        if (size < header || size > parent->n) { *parent->error = "invalid box size"; break; }
        parent->p += size;
        parent->n -= size;
        if (!memcmp(p + 4, type, 4)) return (Span){p + header, size - header, parent->error};
    }
    return (Span){NULL, 0, parent->error};
}

static Span box(Span parent, const char *type) { return take(&parent, type); }

static uint32_t count(Span t, unsigned stride)
{
    if (t.n < 8 || word(t.p) || (t.n - 8) % stride ||
        word(t.p + 4) != (t.n - 8) / stride) return 0;
    return word(t.p + 4);
}

// A sample can contain several hidden references before its displayed frame.
// A disposable last frame alone does not make the entire sample disposable.
static int frames(const uint8_t *p, const uint8_t *end)
{
    int n = 0;
    while (p < end) {
        unsigned h = *p++, type = (h >> 3) & 15;
        if ((h & 0x83) != 2) return -1;
        if (h & 4) {
            if (p == end) return -1;
            ++p;
        }
        uint64_t length = 0;
        for (unsigned shift = 0; ; shift += 7) {
            if (p == end || shift >= 56) return -1;
            uint8_t b = *p++;
            length |= (uint64_t)(b & 127) << shift;
            if (!(b & 128)) break;
        }
        if (length > (uint64_t)(end - p)) return -1;
        if (type == 3 || type == 6) {
            if (!length) return -1;
            if (n < 2) ++n;
        }
        p += length;
    }
    return n;
}

static const char *inspect(BaldurAv1Map *view, Span file, Span stbl)
{
    Span sd = box(stbl, "stsd");
    if (sd.n < 16 || memcmp(sd.p + 12, "av01", 4)) return NULL;
    if (word(sd.p + 4) != 1) return "multiple AV1 sample descriptions";
    ++view->tracks;
    Span dep = box(stbl, "sdtp");
    if (!dep.p) return NULL;
    Span sz = box(stbl, "stsz"), sc = box(stbl, "stsc"), co = box(stbl, "stco");
    unsigned width = 4;
    if (!co.p) { co = box(stbl, "co64"); width = 8; }
    if (sz.n < 12 || word(sz.p) || word(sz.p + 4)) return "expected variable sample sizes";
    uint32_t total = word(sz.p + 8), runs = count(sc, 12), chunks = count(co, width);
    if (sz.n != 12 + 4ULL * total || dep.n != 4ULL + total || word(dep.p) ||
        !runs || !chunks || word(sc.p + 8) != 1) return "inconsistent sample tables";
    Span rest = file, data = take(&rest, "mdat");
    if (!data.p || take(&rest, "mdat").p) return "expected one media data box";
    uint64_t first = data.p - file.p, last = first + data.n;
    uint32_t index = 0, run = 0;
    for (uint64_t chunk = 1; chunk <= chunks; ++chunk) {
        const uint8_t *row = sc.p + 8 + 12ULL * run;
        if (run + 1 < runs && word(row + 12) == chunk) { ++run; row += 12; }
        uint32_t num = word(row + 4);
        if (!num || num > total - index || word(row + 8) != 1) return "invalid chunk run";
        const uint8_t *entry = co.p + 8 + width * (chunk - 1);
        uint64_t off = width == 8 ? wide(entry) : word(entry);
        for (uint32_t k = 0; k < num; ++k, ++index) {
            uint32_t bytes = word(sz.p + 12 + 4ULL * index);
            if (off < first || off > last || !bytes || bytes > last - off)
                return "sample outside media data";
            uint8_t *flags = dep.p + 4 + index;
            if ((*flags & 12) == 8) {
                ++view->candidates;
                int units = frames(file.p + off, file.p + off + bytes);
                if (units < 0) return "invalid AV1 OBU";
                if (units > 1) {
                    *flags &= (uint8_t)~12u; // sample_is_depended_on = unknown
                    ++view->changed;
                }
            }
            off += bytes;
        }
    }
    if (index != total || run + 1 != runs) return "incomplete sample mapping";
    view->samples += total;
    return NULL;
}

void baldur_av1_unmap(BaldurAv1Map *file)
{
    if (file->data) munmap(file->data, file->length);
    *file = (BaldurAv1Map){0};
}

const char *baldur_av1_map(const char *path, BaldurAv1Map *out)
{
    *out = (BaldurAv1Map){0};
    int fd = open(path, O_RDONLY);
    if (fd < 0) return "cannot open input file";
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 8 ||
        (uintmax_t)st.st_size > SIZE_MAX) {
        close(fd);
        return "invalid input file";
    }
    uint8_t *p = mmap(NULL, st.st_size, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    close(fd);
    if (p == MAP_FAILED) return "cannot map input";
    out->data = p;
    out->length = (size_t)st.st_size;
    const char *error = NULL;
    Span file = {p, out->length, &error};
    Span moov = box(file, "moov"), track;
    if (box(moov, "mvex").p || box(file, "moof").p) error = "fragmented MP4 unsupported";
    while (!error && (track = take(&moov, "trak")).p) {
        Span table = box(box(box(track, "mdia"), "minf"), "stbl");
        if (!error) {
            const char *why = inspect(out, file, table);
            if (!error) error = why;
        }
    }
    if (!error && !out->tracks) error = "no unencrypted av01 track";
    if (error) baldur_av1_unmap(out);
    return error;
}

#ifndef BALDUR_AV1_LIBRARY
int main(int argc, char **argv)
{
    if (argc < 2 || argc > 3) {
        fprintf(stderr, "usage: baldur-av1-deps input.mp4 [new-output.mp4]\n");
        return 2;
    }
    BaldurAv1Map file;
    const char *error = baldur_av1_map(argv[1], &file);
    if (error) { fprintf(stderr, "baldur-av1-deps: %s\n", error); return 1; }
    printf("tracks=%u samples_with_sdtp=%zu disposable=%zu multi_frame=%zu\n",
           file.tracks, file.samples, file.candidates, file.changed);
    if (argc == 3 && file.changed) {
        int out = open(argv[2], O_CREAT | O_EXCL | O_WRONLY, 0644);
        if (out < 0) { perror(argv[2]); baldur_av1_unmap(&file); return 1; }
        size_t pos = 0;
        while (pos < file.length) {
            size_t n = file.length - pos;
            ssize_t done = write(out, file.data + pos, n > 8388608 ? 8388608 : n);
            if (done < 0 && errno == EINTR) continue;
            if (done <= 0) break;
            pos += done;
        }
        if (close(out) || pos != file.length) {
            unlink(argv[2]);
            baldur_av1_unmap(&file);
            fprintf(stderr, "incomplete output\n");
            return 1;
        }
        printf("wrote=%zu\n", pos);
    } else if (argc == 3) puts("no changes, no output written");
    baldur_av1_unmap(&file);
    return 0;
}
#endif
