/**
 * @file gr_conv.h
 * @brief Uniformly partitioned overlap-save convolution with no added latency: the partition is the signal block.
 *
 * Several input channels share one engine. Their spectra are kept in a frequency domain delay line, so any number
 * of filter sets can be applied to them and mixed into a few spectra, which need one inverse transform per pair
 * of real output signals.
 */

#pragma once

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstddef>
#include <utility>
#include <vector>

namespace gramsci {

// Iterative radix-2 complex FFT of a fixed power of two size
class Fft {
public:
    void setup(int size) {
        n = size;
        twiddle.resize(static_cast<size_t>(n / 2));
        for (int i = 0; i < n / 2; ++i) {
            const double a = -2.0 * 3.14159265358979323846 * i / n;
            twiddle[static_cast<size_t>(i)] = {static_cast<float>(std::cos(a)), static_cast<float>(std::sin(a))};
        }
        swaps.clear();
        for (int i = 1, j = 0; i < n; ++i) {
            int bit = n >> 1;
            for (; j & bit; bit >>= 1) j ^= bit;
            j ^= bit;
            if (i < j) swaps.emplace_back(i, j);
        }
    }

    // in place; the inverse is not scaled
    void transform(std::complex<float>* x, bool inverse) const {
        for (const auto& s : swaps) std::swap(x[s.first], x[s.second]);
        for (int len = 2; len <= n; len <<= 1) {
            const int half = len >> 1, step = n / len;
            for (int i = 0; i < n; i += len) {
                for (int k = 0; k < half; ++k) {
                    const std::complex<float> t = twiddle[static_cast<size_t>(k * step)];
                    const float wr = t.real(), wi = inverse ? -t.imag() : t.imag();
                    const std::complex<float> b = x[i + k + half];
                    const std::complex<float> v{b.real() * wr - b.imag() * wi, b.real() * wi + b.imag() * wr};
                    const std::complex<float> u = x[i + k];
                    x[i + k] = u + v;
                    x[i + k + half] = u - v;
                }
            }
        }
    }

    int n = 0;

private:
    std::vector<std::complex<float>> twiddle;
    std::vector<std::pair<int, int>> swaps;
};

// Real and imaginary parts in separate arrays: [filter or channel][partition][bin]
struct SpectraSet {
    int channels = 0, partitions = 0, bins = 0;
    std::vector<float> re, im;

    void resize(int c, int p, int b) {
        channels = c;
        partitions = p;
        bins = b;
        re.assign(static_cast<size_t>(c) * static_cast<size_t>(p) * static_cast<size_t>(b), 0.0f);
        im = re;
    }
    size_t offset(int c, int p) const { return static_cast<size_t>((c * partitions + p) * bins); }
};

class PartitionedConvolver {
public:
    // block must be a power of two
    void setup(int blockSize, int channels, int partitions) {
        block = blockSize;
        fft.setup(2 * block);
        line.resize(channels, std::max(1, partitions), block + 1);
        previous.assign(static_cast<size_t>(channels) * static_cast<size_t>(block), 0.0f);
        work.assign(static_cast<size_t>(2 * block), {});
        pos = 0;
    }

    bool matches(int blockSize, int channels, int partitions) const {
        return blockSize == block && channels == line.channels && partitions == line.partitions;
    }

    int partitionsFor(size_t taps) const { return static_cast<int>((taps + static_cast<size_t>(block) - 1) / block); }

    // spectra of an impulse response for every channel: one vector of taps per channel
    SpectraSet prepare(const std::vector<std::vector<float>>& impulses, int partitions) {
        SpectraSet set;
        set.resize(static_cast<int>(impulses.size()), partitions, block + 1);
        const float scale = 1.0f / static_cast<float>(2 * block);       // of the unscaled inverse transform
        for (int c = 0; c < set.channels; ++c) {
            const std::vector<float>& h = impulses[static_cast<size_t>(c)];
            for (int p = 0; p < partitions; ++p) {
                std::fill(work.begin(), work.end(), std::complex<float>{});
                for (int i = 0; i < block; ++i) {
                    const size_t k = static_cast<size_t>(p) * block + i;
                    if (k < h.size()) work[static_cast<size_t>(i)] = h[k] * scale;
                }
                fft.transform(work.data(), false);
                const size_t o = set.offset(c, p);
                for (int b = 0; b <= block; ++b) {
                    set.re[o + b] = work[static_cast<size_t>(b)].real();
                    set.im[o + b] = work[static_cast<size_t>(b)].imag();
                }
            }
        }
        return set;
    }

    // call once per block, then push every channel (two at a time costs one transform)
    void advance() { pos = (pos + 1) % line.partitions; }

    // b / chb may be absent (chb < 0)
    template <typename Sample>
    void push(int cha, const Sample* a, float gainA, int chb, const Sample* b, float gainB) {
        const int n = 2 * block;
        float* pa = previous.data() + static_cast<size_t>(cha) * block;
        float* pb = chb >= 0 ? previous.data() + static_cast<size_t>(chb) * block : nullptr;
        for (int i = 0; i < block; ++i) {
            const float na = static_cast<float>(a[i]) * gainA;
            const float nb = pb ? static_cast<float>(b[i]) * gainB : 0.0f;
            work[static_cast<size_t>(i)] = {pa[i], pb ? pb[i] : 0.0f};
            work[static_cast<size_t>(i + block)] = {na, nb};
            pa[i] = na;
            if (pb) pb[i] = nb;
        }
        fft.transform(work.data(), false);
        const size_t oa = line.offset(cha, pos);
        const size_t ob = pb ? line.offset(chb, pos) : 0;
        for (int k = 0; k <= block; ++k) {          // split the spectra of the two real signals
            const std::complex<float> z = work[static_cast<size_t>(k)];
            const std::complex<float> m = std::conj(work[static_cast<size_t>((n - k) % n)]);
            line.re[oa + k] = 0.5f * (z.real() + m.real());
            line.im[oa + k] = 0.5f * (z.imag() + m.imag());
            if (pb) {
                line.re[ob + k] = 0.5f * (z.imag() - m.imag());
                line.im[ob + k] = -0.5f * (z.real() - m.real());
            }
        }
    }

    // adds input channel `ch` filtered by filter `f` of the set into a spectrum of block + 1 bins
    void accumulate(const SpectraSet& set, int f, int ch, float* re, float* im) const {
        const int parts = std::min(set.partitions, line.partitions);
        for (int p = 0; p < parts; ++p) {
            const size_t h = set.offset(f, p);
            const size_t x = line.offset(ch, (pos - p + line.partitions) % line.partitions);
            const float* hr = set.re.data() + h;
            const float* hi = set.im.data() + h;
            const float* xr = line.re.data() + x;
            const float* xi = line.im.data() + x;
            for (int k = 0; k <= block; ++k) {
                re[k] += hr[k] * xr[k] - hi[k] * xi[k];
                im[k] += hr[k] * xi[k] + hi[k] * xr[k];
            }
        }
    }

    // two spectra back to two blocks of samples, with a single inverse transform
    void inverse(const float* aRe, const float* aIm, const float* bRe, const float* bIm, float* a, float* b) {
        const int n = 2 * block;
        for (int k = 0; k <= block; ++k) {
            work[static_cast<size_t>(k)] = {aRe[k] - bIm[k], aIm[k] + bRe[k]};
            if (k > 0 && k < block) work[static_cast<size_t>(n - k)] = {aRe[k] + bIm[k], bRe[k] - aIm[k]};
        }
        fft.transform(work.data(), true);
        for (int i = 0; i < block; ++i) {           // overlap-save: the second half is the valid one
            a[i] = work[static_cast<size_t>(i + block)].real();
            b[i] = work[static_cast<size_t>(i + block)].imag();
        }
    }

    int blockSize() const { return block; }
    int channelCount() const { return line.channels; }
    int partitionCount() const { return line.partitions; }

private:
    int block = 0;
    int pos = 0;
    Fft fft;
    SpectraSet line;
    std::vector<float> previous;
    std::vector<std::complex<float>> work;
};

}  // namespace gramsci
