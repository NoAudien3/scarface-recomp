// at9enc IN.pcm OUT.bin: 48 kHz stereo 16-bit samples to ATRAC9 at 192 kb/s, the superframes alone (make_theme.py
// writes the header). Written from LibAtrac9 (MIT, Alex Barney), an open decoder: its tables, its structures and its own
// bit allocation are used here, so that what this counts is what a decoder reads.
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bit_allocation.h"
#include "decinit.h"
#include "huffCodes.h"
#include "structures.h"
#include "tables.h"
#include "utility.h"

enum { N = 256, H = N / 2, CH = 2, SUPER = 512, FRAMES = 4, BANDS = 16 };  // 16 bands: up to 18 kHz

typedef struct { uint8_t* out; int at; } Bits;   // out may be null: only counts

static void Put(Bits* b, int v, int n) {
    if (b->out) for (int i = n - 1; i >= 0; i--, b->at++) b->out[b->at >> 3] |= (uint8_t)(((v >> i) & 1) << (7 - (b->at & 7)));
    else b->at += n;
}
static void PutCode(Bits* b, const HuffmanCodebook* h, int v) { Put(b, h->Codes[v], h->Bits[v]); }

static double g_dct[N][N];

// what the decoder's overlap-add undoes: the frame's own samples and the next one's
static void Forward(const double* x, double* X) {
    const double* w = MdctWindow[2];
    double d[N];
    for (int i = 0; i < H; i++) {
        d[i + H] = w[i] * x[i] - w[N - 1 - i] * x[N - 1 - i];
        d[H - 1 - i] = -w[N - 1 - i] * x[N + i] - w[i] * x[2 * N - 1 - i];
    }
    for (int k = 0; k < N; k++) {
        double s = 0;
        for (int i = 0; i < N; i++) s += d[i] * g_dct[k][i];
        X[k] = s * 2 / N;
    }
}

// the decoder's rule for which of two codebooks a unit uses
static void Codebooks(Channel* c, int units) {
    int* sf = c->ScaleFactors; int avg = 0;
    memset(c->CodebookSet, 0, sizeof c->CodebookSet);
    sf[units] = sf[units - 1];
    for (int i = 0; i < 12; i++) avg += sf[i];
    avg = units > 12 ? (avg + 6) / 12 : 0;
    for (int i = 8; i < units; i++) {
        const int lo = Min(sf[i - 1], sf[i + 1]);
        if (sf[i] - lo >= 3 || 2 * sf[i] - sf[i - 1] - sf[i + 1] >= 3) c->CodebookSet[i] = 1;
        else if (i >= 12 && sf[i] - lo >= 2 && sf[i] >= avg - (QuantUnitToCoeffCount[i] == 16)) c->CodebookSet[i] = 1;
    }
    sf[units] = 0;
}

static int Level(double x, int most) { const int q = (int)lrint(x); return q > most ? most : q < -most ? -most : q; }

// steps of 16 or more would have to wrap round, which not every decoder does
static int Distance(Bits* b, const Channel* c, const int* base, int units, int mode) {
    int need = 2;
    for (int i = 0; i < units; i++) {
        const int d = c->ScaleFactors[i] - base[i];
        while (need < 6 && (d < -(1 << (need - 1)) || d >= 1 << (need - 1) || !HuffmanScaleFactorsSigned[need].Bits[d & ((1 << need) - 1)])) need++;
    }
    if (need > 5) return 0;
    Put(b, mode, 2); Put(b, need - 2, 2);
    for (int i = 0; i < units; i++) PutCode(b, &HuffmanScaleFactorsSigned[need], (c->ScaleFactors[i] - base[i]) & ((1 << need) - 1));
    return 1;
}
static int Delta(Bits* b, const Channel* c, int units, int weights) {
    int v[31], lo = 99, hi = 0, n = 3;
    for (int i = 0; i < units; i++) { v[i] = c->ScaleFactors[i] + ScaleFactorWeights[weights][i]; lo = Min(lo, v[i]); hi = Max(hi, v[i]); }
    lo = Min(lo, 31);
    while (hi - lo >= 1 << n) n++;
    if (n > 6) return 0;
    Put(b, 0, 2); Put(b, weights, 3); Put(b, lo, 5); Put(b, n - 3, 2); Put(b, v[0] - lo, n);
    for (int i = 1; i < units; i++) PutCode(b, &HuffmanScaleFactorsUnsigned[n], (v[i] - v[i - 1]) & ((1 << n) - 1));
    return 1;
}
// the ways to write the scale factors: 0..7 deltas, 8 against the last frame, 9 against the left channel
static int Scales(Bits* b, const Channel* c, const Block* k, int first, int units, int way) {
    if (way < 8) return Delta(b, c, units, way);
    if (way == 8 ? first : !c->ChannelIndex) return 0;
    if (way == 8) return Distance(b, c, c->ScaleFactorsPrev, units, c->ChannelIndex ? 3 : 2);
    return Distance(b, c, k->Channels[0].ScaleFactors, units, 1);
}
static int Shortest(const Channel* c, const Block* k, int first, int units) {
    int way = -1, least = 1 << 30;
    for (int w = 0; w < 10; w++) { Bits t = {NULL, 0}; if (Scales(&t, c, k, first, units, w) && t.at < least) { least = t.at; way = w; } }
    return way;
}

typedef struct { int start, value, edge; } Shape;

static double g_mask[CH][MAX_QUANT_UNITS];
static int g_way[CH];

// one frame's bits with the noise shaped as asked; *noise is how far that is above what the music hides
static int Write(Block* k, const Shape* s, int first, uint8_t* out, double* noise) {
    Bits b = {out, 0};
    const int units = BandToQuantUnitCount[BANDS];
    k->QuantizationUnitCount = units; k->GradientMode = 1; k->GradientBoundary = s->edge;
    k->GradientStartUnit = s->start; k->GradientStartValue = s->value; k->GradientEndUnit = k->GradientEndValue = 31;
    CreateGradient(k);
    Put(&b, !first, 1); Put(&b, 0, 1);
    Put(&b, BANDS - 3, 4); Put(&b, BANDS - 3, 4); Put(&b, 0, 1);
    Put(&b, 1, 2); Put(&b, s->start, 5); Put(&b, s->value, 5);
    Put(&b, s->edge, 4);
    Put(&b, 0, 1); Put(&b, 0, 1); Put(&b, 0, 1);  // left first, no shared bands, no extension
    *noise = 0;
    for (int n = 0; n < CH; n++) {
        Channel* c = &k->Channels[n];
        CalculateMask(c); CalculatePrecisions(c);
        Scales(&b, c, k, first, units, g_way[n]);
        int fine[N];
        for (int i = 0; i < units; i++) {
            const int p = c->Precisions[i], f = c->PrecisionsFine[i], at = QuantUnitToCoeffIndex[i], end = QuantUnitToCoeffIndex[i + 1];
            const double scale = SpectrumScale[c->ScaleFactors[i]];
            double e = 0;
            int top = at;
            for (int j = at; j < end; j++) if (fabs(c->Spectra[j]) > fabs(c->Spectra[top])) top = j;
            for (int j = at; j < end; j++) {
                const double x = c->Spectra[j] / scale;
                int q = Level(x * QuantizerInverseStepSize[p], (1 << p) - 1);
                // the small units have no code for nothing at all: silence is half of the smallest scale there is
                if (j == top && abs(q) < 1 << (p - 1)) q = x < 0 ? -(1 << (p - 1)) : 1 << (p - 1);
                c->QuantizedSpectra[j] = q;
                double y = q * QuantizerStepSize[p];
                if (f) { fine[j] = Level((x - y) / QuantizerFineStepSize[f], (1 << f) - 1); y += fine[j] * QuantizerFineStepSize[f]; }
                e += (x - y) * (x - y);
            }
            *noise += (end - at) * log2(1 + e * scale * scale / (end - at) / g_mask[n][i]);
            if (p + 1 > 7) { for (int j = at; j < end; j++) Put(&b, c->QuantizedSpectra[j], p + 1); continue; }
            const HuffmanCodebook* h = &HuffmanSpectrum[c->CodebookSet[i]][p + 1][QuantUnitToCodebookIndex[i]];
            for (int j = at; j < end; j += h->ValueCount) {
                int v = 0;
                for (int m = 0; m < h->ValueCount; m++) v |= (c->QuantizedSpectra[j + m] & ((1 << h->ValueBits) - 1)) << (m * h->ValueBits);
                if (!h->Bits[v]) { fprintf(stderr, "no code for %d\n", v); exit(1); }
                PutCode(&b, h, v);
            }
        }
        for (int i = 0; i < units; i++)
            if (c->PrecisionsFine[i]) for (int j = QuantUnitToCoeffIndex[i]; j < QuantUnitToCoeffIndex[i + 1]; j++) Put(&b, fine[j], c->PrecisionsFine[i] + 1);
    }
    return (b.at + 7) & ~7;
}

static void Measure(Channel* c, int n) {
    const int units = BandToQuantUnitCount[BANDS];
    double e[MAX_QUANT_UNITS];
    for (int i = 0; i < units; i++) {
        double most = 0, sum = 0;
        for (int j = QuantUnitToCoeffIndex[i]; j < QuantUnitToCoeffIndex[i + 1]; j++) { most = fmax(most, fabs(c->Spectra[j])); sum += c->Spectra[j] * c->Spectra[j]; }
        int sf = 0;
        while (sf < 31 && most >= SpectrumScale[sf]) sf++;
        c->ScaleFactors[i] = sf;
        e[i] = 10 * log10(sum / QuantUnitToCoeffCount[i] + 1e-9);
    }
    for (int i = 0; i < units; i++) {  // loud units hide noise in their neighbours, more so above them
        double m = -20;
        for (int j = 0; j < units; j++) m = fmax(m, e[j] - 16 - (i >= j ? 2.5 * (i - j) : 6.0 * (j - i)));
        g_mask[n][i] = pow(10, m / 10);
    }
}

int main(int argc, char** argv) {
    static Atrac9Handle a;
    unsigned char config[4] = {0xFE, 0x74, 0x0F, 0xF0};
    FILE* f = argc == 3 ? fopen(argv[1], "rb") : NULL;
    if (!f || InitDecoder(&a, config, 16)) { fprintf(stderr, "at9enc IN.pcm OUT.bin\n"); return 1; }
    fseek(f, 0, SEEK_END); const long total = ftell(f) / 4; rewind(f);
    // a decoder's first frame has no frame before it: the music begins one frame late, as the header says
    const long supers = (total + N + N * FRAMES - 1) / (N * FRAMES);
    int16_t* pcm = calloc((size_t)(supers * FRAMES + 2) * N * CH, 2);
    if (fread(pcm + N * CH, 4, (size_t)total, f) != (size_t)total) return 1;
    fclose(f);
    FILE* o = fopen(argv[2], "wb");
    if (!o) return 1;
    for (int k = 0; k < N; k++) for (int i = 0; i < N; i++) g_dct[k][i] = cos(M_PI / N * (i + 0.5) * (k + 0.5));
    // where the noise starts to rise. Only the gradient mode Sony's files have, and no start below 8 or odd: FFmpeg's curve
    // has 6 for 16 in its middle (at9_tab_b_dist), which these never read, so every decoder agrees
    static const int starts[] = {8, 14, 18, 20, 22, 24, 26};
    Block* k = &a.Frame.Blocks[0];
    for (long s = 0; s < supers; s++) {
        uint8_t out[SUPER + 1024] = {0};
        int used = 0;
        for (int n = 0; n < FRAMES; n++) {
            const int room = (SUPER - used) / (FRAMES - n) * 8;
            for (int c = 0; c < CH; c++) {
                double x[2 * N];
                for (int i = 0; i < 2 * N; i++) x[i] = pcm[((s * FRAMES + n) * N + i) * CH + c];
                Forward(x, k->Channels[c].Spectra);
                Measure(&k->Channels[c], c);
                Codebooks(&k->Channels[c], BandToQuantUnitCount[BANDS]);
                g_way[c] = Shortest(&k->Channels[c], k, n == 0, BandToQuantUnitCount[BANDS]);
            }
            Shape best = {0}; double least = 1e30, noise;
            for (unsigned i = 0; i < sizeof starts / sizeof *starts; i++) {
                Shape t = {starts[i], 30, 0};
                int lo = 0, hi = 30;
                if (Write(k, &t, n == 0, NULL, &noise) > room) continue;
                while (lo < hi) { t.value = (lo + hi) / 2; if (Write(k, &t, n == 0, NULL, &noise) <= room) hi = t.value; else lo = t.value + 1; }
                t.value = hi;
                for (int e = 8; e; e /= 2) { t.edge += e; if (Write(k, &t, n == 0, NULL, &noise) > room) t.edge -= e; }
                Write(k, &t, n == 0, NULL, &noise);
                if (noise < least) { least = noise; best = t; }
            }
            if (least == 1e30) { fprintf(stderr, "a frame does not fit\n"); return 1; }
            used += Write(k, &best, n == 0, out + used, &noise) / 8;
            for (int c = 0; c < CH; c++) memcpy(k->Channels[c].ScaleFactorsPrev, k->Channels[c].ScaleFactors, sizeof k->Channels[c].ScaleFactors);
        }
        if (fwrite(out, SUPER, 1, o) != 1) return 1;
    }
    return fclose(o) != 0;
}
