// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "session/encode/color_convert.hpp"

#include <intrin.h>
#include <tmmintrin.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>

namespace shade {

namespace {

// 8.8 fixed-point coefficients for limited-range YCbCr from 8-bit RGB:
// Y = 16 + (yr*R + yg*G + yb*B) / 256, Cb/Cr = 128 + (...) / 256.
struct Coefficients {
	int yr, yg, yb;
	int ur, ug, ub;
	int vr, vg, vb;
};

constexpr Coefficients kBt601{66, 129, 25, -38, -74, 112, 112, -94, -18};
constexpr Coefficients kBt709{47, 157, 16, -26, -87, 112, 112, -102, -10};

inline uint8_t clamp8(int x) {
	return (uint8_t)(x < 0 ? 0 : (x > 255 ? 255 : x));
}

struct Planes {
	const uint8_t *bgra;
	int bgra_stride;
	int width;
	uint8_t *y;
	int y_stride;
	uint8_t *u;
	int u_stride;
	uint8_t *v;
	int v_stride;
};

// Columns [x_begin, width) of one row pair.
void convert_pair_scalar(const Planes &p, const Coefficients &c, int pair, int x_begin) {
	const uint8_t *row0 = p.bgra + (size_t)(2 * pair) * p.bgra_stride;
	const uint8_t *row1 = row0 + p.bgra_stride;
	uint8_t *y0 = p.y + (size_t)(2 * pair) * p.y_stride;
	uint8_t *y1 = y0 + p.y_stride;
	uint8_t *urow = p.u + (size_t)pair * p.u_stride;
	uint8_t *vrow = p.v + (size_t)pair * p.v_stride;
	for (int x = x_begin; x < p.width; x += 2) {
		const uint8_t *p00 = row0 + 4 * x;
		const uint8_t *p01 = p00 + 4;
		const uint8_t *p10 = row1 + 4 * x;
		const uint8_t *p11 = p10 + 4;
		y0[x] = (uint8_t)(((c.yr * p00[2] + c.yg * p00[1] + c.yb * p00[0] + 128) >> 8) + 16);
		y0[x + 1] = (uint8_t)(((c.yr * p01[2] + c.yg * p01[1] + c.yb * p01[0] + 128) >> 8) + 16);
		y1[x] = (uint8_t)(((c.yr * p10[2] + c.yg * p10[1] + c.yb * p10[0] + 128) >> 8) + 16);
		y1[x + 1] = (uint8_t)(((c.yr * p11[2] + c.yg * p11[1] + c.yb * p11[0] + 128) >> 8) + 16);
		int r = (p00[2] + p01[2] + p10[2] + p11[2] + 2) >> 2;
		int g = (p00[1] + p01[1] + p10[1] + p11[1] + 2) >> 2;
		int b = (p00[0] + p01[0] + p10[0] + p11[0] + 2) >> 2;
		urow[x / 2] = clamp8(((c.ur * r + c.ug * g + c.ub * b + 128) >> 8) + 128);
		vrow[x / 2] = clamp8(((c.vr * r + c.vg * g + c.vb * b + 128) >> 8) + 128);
	}
}

// The scalar arithmetic above, eight pixels of a row pair at a time, to
// the same bytes. A pixel's channels widen to 16 bits as B G R A, so a
// pmaddwd against (b, g, r, 0) coefficients and a horizontal add give its
// sum.
struct SimdCoefficients {
	__m128i y, u, v;

	explicit SimdCoefficients(const Coefficients &c)
		: y(_mm_setr_epi16((short)c.yb, (short)c.yg, (short)c.yr, 0, (short)c.yb, (short)c.yg, (short)c.yr, 0)),
		  u(_mm_setr_epi16((short)c.ub, (short)c.ug, (short)c.ur, 0, (short)c.ub, (short)c.ug, (short)c.ur, 0)),
		  v(_mm_setr_epi16((short)c.vb, (short)c.vg, (short)c.vr, 0, (short)c.vb, (short)c.vg, (short)c.vr, 0)) {}
};

// Four pixels' 32-bit sums against `coef`, from two pixels' widened
// channels in each of `a` and `b`.
inline __m128i dot4(__m128i a, __m128i b, __m128i coef) {
	return _mm_hadd_epi32(_mm_madd_epi16(a, coef), _mm_madd_epi16(b, coef));
}

// Eight luma bytes of one row (in the low half), from its eight pixels
// widened in pairs.
inline __m128i luma8(const __m128i px[4], __m128i coef) {
	const __m128i round = _mm_set1_epi32(128);
	const __m128i offset = _mm_set1_epi32(16);
	__m128i lo = _mm_add_epi32(_mm_srai_epi32(_mm_add_epi32(dot4(px[0], px[1], coef), round), 8), offset);
	__m128i hi = _mm_add_epi32(_mm_srai_epi32(_mm_add_epi32(dot4(px[2], px[3], coef), round), 8), offset);
	__m128i words = _mm_packs_epi32(lo, hi);
	return _mm_packus_epi16(words, words);
}

// Four chroma values (32-bit) from four 2x2 blocks' averaged channels.
inline __m128i chroma4(__m128i avg01, __m128i avg23, __m128i coef) {
	const __m128i round = _mm_set1_epi32(128);
	return _mm_add_epi32(_mm_srai_epi32(_mm_add_epi32(dot4(avg01, avg23, coef), round), 8), round);
}

void convert_pair_ssse3(const Planes &p, const Coefficients &c, const SimdCoefficients &k, int pair) {
	const uint8_t *row0 = p.bgra + (size_t)(2 * pair) * p.bgra_stride;
	const uint8_t *row1 = row0 + p.bgra_stride;
	uint8_t *y0 = p.y + (size_t)(2 * pair) * p.y_stride;
	uint8_t *y1 = y0 + p.y_stride;
	uint8_t *urow = p.u + (size_t)pair * p.u_stride;
	uint8_t *vrow = p.v + (size_t)pair * p.v_stride;
	const __m128i zero = _mm_setzero_si128();
	const __m128i two = _mm_set1_epi16(2);
	int simd_width = p.width & ~7;
	for (int x = 0; x < simd_width; x += 8) {
		// Each row's eight pixels, two to a register, channels widened.
		__m128i top[4], bottom[4];
		for (int r = 0; r < 2; ++r) {
			const uint8_t *src = (r == 0 ? row0 : row1) + 4 * x;
			__m128i *px = r == 0 ? top : bottom;
			__m128i a = _mm_loadu_si128((const __m128i *)src);
			__m128i b = _mm_loadu_si128((const __m128i *)(src + 16));
			px[0] = _mm_unpacklo_epi8(a, zero);
			px[1] = _mm_unpackhi_epi8(a, zero);
			px[2] = _mm_unpacklo_epi8(b, zero);
			px[3] = _mm_unpackhi_epi8(b, zero);
		}
		_mm_storel_epi64((__m128i *)(y0 + x), luma8(top, k.y));
		_mm_storel_epi64((__m128i *)(y1 + x), luma8(bottom, k.y));

		// Each 2x2 block's channel sums, in a register's low four lanes:
		// the two rows added, then the block's right pixel onto its left.
		__m128i block[4];
		for (int i = 0; i < 4; ++i) {
			__m128i sum = _mm_add_epi16(top[i], bottom[i]);
			block[i] = _mm_add_epi16(sum, _mm_srli_si128(sum, 8));
		}
		__m128i avg01 = _mm_srli_epi16(_mm_add_epi16(_mm_unpacklo_epi64(block[0], block[1]), two), 2);
		__m128i avg23 = _mm_srli_epi16(_mm_add_epi16(_mm_unpacklo_epi64(block[2], block[3]), two), 2);
		__m128i uv = _mm_packs_epi32(chroma4(avg01, avg23, k.u), chroma4(avg01, avg23, k.v));
		uv = _mm_packus_epi16(uv, uv);
		int u4 = _mm_cvtsi128_si32(uv);
		int v4 = _mm_cvtsi128_si32(_mm_srli_si128(uv, 4));
		memcpy(urow + x / 2, &u4, 4);
		memcpy(vrow + x / 2, &v4, 4);
	}
	if (simd_width < p.width) {
		convert_pair_scalar(p, c, pair, simd_width);
	}
}

bool has_ssse3() {
	int info[4];
	__cpuid(info, 1);
	return (info[2] & (1 << 9)) != 0;
}

void convert_rows(const Planes &p, const Coefficients &c, int pair_begin, int pair_end) {
	static const bool ssse3 = has_ssse3();
	if (ssse3) {
		SimdCoefficients k(c);
		for (int pair = pair_begin; pair < pair_end; ++pair) {
			convert_pair_ssse3(p, c, k, pair);
		}
	} else {
		for (int pair = pair_begin; pair < pair_end; ++pair) {
			convert_pair_scalar(p, c, pair, 0);
		}
	}
}

// Threads kept for the conversion, so a frame doesn't pay for starting
// them; the caller runs tasks too. Never destroyed: joining threads while
// the process exits can hang.
class RowPool {
public:
	explicit RowPool(int workers) : workers_(workers) {
		for (int i = 0; i < workers; ++i) {
			std::thread(&RowPool::worker, this).detach();
		}
	}

	int threads() const { return workers_ + 1; }

	// Runs task(0) .. task(count - 1) over the pool and the caller.
	template <typename Fn>
	void run(int count, const Fn &task) {
		std::lock_guard<std::mutex> caller(call_mutex_);
		Job job{[](const void *fn, int i) { (*(const Fn *)fn)(i); }, &task, count};
		{
			std::lock_guard<std::mutex> lock(mutex_);
			job_ = job;
			next_ = 0;
			busy_ = workers_;
			++generation_;
		}
		start_.notify_all();
		work(job);
		std::unique_lock<std::mutex> lock(mutex_);
		done_.wait(lock, [&] { return busy_ == 0; });
	}

private:
	struct Job {
		void (*call)(const void *fn, int i) = nullptr;
		const void *fn = nullptr;
		int count = 0;
	};

	void work(const Job &job) {
		for (int i = next_.fetch_add(1); i < job.count; i = next_.fetch_add(1)) {
			job.call(job.fn, i);
		}
	}

	void worker() {
		uint64_t seen = 0;
		for (;;) {
			Job job;
			{
				std::unique_lock<std::mutex> lock(mutex_);
				start_.wait(lock, [&] { return generation_ != seen; });
				seen = generation_;
				job = job_;
			}
			work(job);
			std::lock_guard<std::mutex> lock(mutex_);
			if (--busy_ == 0) {
				done_.notify_one();
			}
		}
	}

	const int workers_;
	std::mutex call_mutex_; // one run() at a time
	std::mutex mutex_;
	std::condition_variable start_;
	std::condition_variable done_;
	Job job_;
	uint64_t generation_ = 0;
	int busy_ = 0; // workers not yet done with this generation
	std::atomic<int> next_{0};
};

RowPool &row_pool() {
	static RowPool *pool = [] {
		unsigned hw = std::max(1u, std::thread::hardware_concurrency());
		return new RowPool((int)std::min(hw, 8u) - 1);
	}();
	return *pool;
}

} // namespace

void bgra_to_i420(const uint8_t *bgra, int bgra_stride, int width, int height, YuvMatrix matrix, uint8_t *y,
	int y_stride, uint8_t *u, int u_stride, uint8_t *v, int v_stride) {
	const Coefficients &c = matrix == YuvMatrix::Bt709 ? kBt709 : kBt601;
	const Planes p{bgra, bgra_stride, width, y, y_stride, u, u_stride, v, v_stride};
	int pairs = height / 2;
	// A task per ~135 row pairs (a 1080p frame in four), on at most eight
	// threads.
	RowPool &pool = row_pool();
	int tasks = std::clamp(pairs / 135, 1, pool.threads());
	if (tasks == 1) {
		convert_rows(p, c, 0, pairs);
		return;
	}
	int per = (pairs + tasks - 1) / tasks;
	pool.run(tasks, [&](int t) { convert_rows(p, c, t * per, std::min(pairs, (t + 1) * per)); });
}

} // namespace shade
