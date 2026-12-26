#include "index/float_distance.h"

#include <cmath>
#include <cstring>

#include "simsimd.h"

namespace lbug {
namespace vector_extension {

#if defined(__GNUC__)
#define LBUG_VECTOR_KERNELS

// The compiler maps this to whatever registers the target has.
using float8_t __attribute__((vector_size(32))) = float;

// Adds up in several independent sums, because an addition takes several cycles but a new one can
// start in every cycle. SimSIMD keeps a single sum.
template<bool SQUARED_DIFFERENCE>
__attribute__((always_inline)) inline double accumulate(const float* left, const float* right,
    uint32_t dimension) {
    constexpr uint32_t NUM_LANES = 8;
    constexpr uint32_t NUM_SUMS = 4;
    float8_t sums[NUM_SUMS] = {};
    uint32_t i = 0;
    for (; i + NUM_LANES * NUM_SUMS <= dimension; i += NUM_LANES * NUM_SUMS) {
#pragma GCC unroll 4
        for (auto j = 0u; j < NUM_SUMS; j++) {
            float8_t l, r;
            std::memcpy(&l, left + i + j * NUM_LANES, sizeof(l));
            std::memcpy(&r, right + i + j * NUM_LANES, sizeof(r));
            if constexpr (SQUARED_DIFFERENCE) {
                const float8_t difference = l - r;
                sums[j] += difference * difference;
            } else {
                sums[j] += l * r;
            }
        }
    }
    const float8_t sum = (sums[0] + sums[1]) + (sums[2] + sums[3]);
    double result = 0;
    for (auto j = 0u; j < NUM_LANES; j++) {
        result += sum[j];
    }
    for (; i < dimension; i++) {
        if constexpr (SQUARED_DIFFERENCE) {
            result += (left[i] - right[i]) * (left[i] - right[i]);
        } else {
            result += left[i] * right[i];
        }
    }
    return result;
}

static double dot(const float* left, const float* right, uint32_t dimension) {
    return accumulate<false>(left, right, dimension);
}
static double l2Square(const float* left, const float* right, uint32_t dimension) {
    return accumulate<true>(left, right, dimension);
}
#if defined(__x86_64__)
__attribute__((target("avx2,fma"))) static double dotAVX2(const float* left, const float* right,
    uint32_t dimension) {
    return accumulate<false>(left, right, dimension);
}
__attribute__((target("avx2,fma"))) static double l2SquareAVX2(const float* left,
    const float* right, uint32_t dimension) {
    return accumulate<true>(left, right, dimension);
}
#endif
#else
static double dot(const float* left, const float* right, uint32_t dimension) {
    simsimd_distance_t result = 0;
    simsimd_dot_f32(left, right, dimension, &result);
    return result;
}
static double l2Square(const float* left, const float* right, uint32_t dimension) {
    simsimd_distance_t result = 0;
    simsimd_l2sq_f32(left, right, dimension, &result);
    return result;
}
#endif

using kernel_t = double (*)(const float*, const float*, uint32_t);

struct Kernels {
    kernel_t dot;
    kernel_t l2Square;
};

static Kernels getKernels() {
#if defined(LBUG_VECTOR_KERNELS) && defined(__x86_64__)
    if (__builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma")) {
        return {dotAVX2, l2SquareAVX2};
    }
#endif
    return {dot, l2Square};
}

FloatEmbeddingView FloatDistance::getView(const float* values, uint32_t dimension) {
    const auto normSquare = getKernels().dot(values, values, dimension);
    return {values, normSquare > 0 ? 1 / std::sqrt(normSquare) : 0};
}

metric_func_t FloatDistance::getMetricFunction(MetricType metric) {
    const auto [dot, l2Square] = getKernels();
    const auto view = [](const void* embedding) -> const FloatEmbeddingView& {
        return *static_cast<const FloatEmbeddingView*>(embedding);
    };
    switch (metric) {
    case MetricType::Cosine: {
        return [dot, view](const void* left, const void* right, uint32_t dimension) -> double {
            const auto &l = view(left), &r = view(right);
            if (l.inverseNorm == 0 && r.inverseNorm == 0) {
                return 0;
            }
            const auto distance =
                1 - dot(l.values, r.values, dimension) * l.inverseNorm * r.inverseNorm;
            // A NaN becomes 0, as in SimSIMD.
            return distance > 0 ? distance : 0;
        };
    }
    case MetricType::DotProduct: {
        return [dot, view](const void* left, const void* right, uint32_t dimension) {
            return dot(view(left).values, view(right).values, dimension);
        };
    }
    case MetricType::L2: {
        return [l2Square, view](const void* left, const void* right, uint32_t dimension) {
            return std::sqrt(l2Square(view(left).values, view(right).values, dimension));
        };
    }
    case MetricType::L2_SQUARE: {
        return [l2Square, view](const void* left, const void* right, uint32_t dimension) {
            return l2Square(view(left).values, view(right).values, dimension);
        };
    }
    default: {
        UNREACHABLE_CODE;
    }
    }
}

} // namespace vector_extension
} // namespace lbug
