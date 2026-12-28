// time per cosine distance: SimSIMD against the build kernel
#include "index/float_distance.h"
#include "simsimd.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <random>
#include <vector>
using namespace lbug::vector_extension;
int main() {
    volatile double sink = 0;
    for (unsigned d : {128u, 384u, 768u, 1536u}) {
        for (unsigned n : {200u, 40000u * 384u / d}) {
            std::mt19937 rng(1); std::normal_distribution<float> normal;
            std::vector<float> v(size_t(n) * d); for (auto& x : v) { x = normal(rng); }
            std::vector<FloatEmbeddingView> views; for (unsigned i = 0; i < n; i++) { views.push_back(FloatDistance::getView(&v[size_t(i) * d], d)); }
            const auto kernel = FloatDistance::getBatchMetricFunction(MetricType::Cosine);
            const auto time = [&](auto&& f) { double best = 1e18; for (int k = 0; k < 9; k++) { unsigned j = 1; const auto t = std::chrono::steady_clock::now(); for (unsigned i = 0; i < 60000; i++) { j = (j * 1103515245u + 12345u) % n; sink = sink + f(i % n, j); } best = std::min(best, std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t).count() / 60000); } return best; };
            const auto a = time([&](unsigned i, unsigned j) { simsimd_distance_t r; simsimd_cos_f32(&v[size_t(i) * d], &v[size_t(j) * d], d, &r); return r; });
            const auto batch = [&](unsigned size) { return time([&](unsigned i, unsigned j) { const void* r[32]; double d32[32]; for (unsigned k = 0; k < size; k++) { r[k] = &views[(j + k * 7919u) % n]; } kernel(&views[i], {r, size}, d, d32); return d32[0]; }) / size; };
            const auto one = batch(1), four = batch(4), many = batch(32);
std::printf("dim %4u, %6u vectors, ns per distance: SimSIMD %6.1f, this PR one at a time %6.1f (%.2fx), 4 %6.1f (%.2fx), 32 %6.1f (%.2fx)\n", d, n, a, one, a / one, four, a / four, many, a / many);
        }
    }
}
