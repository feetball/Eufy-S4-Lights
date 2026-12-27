// CPython's random.Random (Mersenne Twister), seeded from an int, with the
// few methods wled.py uses. With it the effects that have a random element
// come out exactly as on the Python bridge for the same seed.
#pragma once

#include <cmath>
#include <cstdint>
#include <set>
#include <stdexcept>
#include <vector>

class PyRandom {
 public:
  explicit PyRandom(long long seed) {
    unsigned long long n = seed < 0 ? 0ULL - static_cast<unsigned long long>(seed) : static_cast<unsigned long long>(seed);
    std::vector<uint32_t> key;
    while (n) {
      key.push_back(static_cast<uint32_t>(n & 0xFFFFFFFFu));
      n >>= 32;
    }
    if (key.empty()) key.push_back(0);
    initByArray(key);
  }

  uint32_t getrandbits(int k) { return k <= 0 ? 0 : next() >> (32 - k); }  // k <= 32

  long randbelow(long n) {
    int k = 0;
    for (unsigned long v = static_cast<unsigned long>(n); v; v >>= 1) k++;
    long r = getrandbits(k);
    while (r >= n) r = getrandbits(k);
    return r;
  }

  long randrange(long n) { return randbelow(n); }

  template <typename T>
  const T& choice(const std::vector<T>& seq) {
    if (seq.empty()) throw std::out_of_range("choice from an empty sequence");
    return seq[randbelow(static_cast<long>(seq.size()))];
  }

  template <typename T>
  void shuffle(std::vector<T>& x) {
    for (long i = static_cast<long>(x.size()) - 1; i >= 1; i--) {
      const long j = randbelow(i + 1);
      std::swap(x[i], x[j]);
    }
  }

  template <typename T>
  std::vector<T> sample(const std::vector<T>& population, long k) {
    const long n = static_cast<long>(population.size());
    if (k < 0 || k > n) throw std::invalid_argument("sample larger than population or is negative");
    std::vector<T> result(k);
    long setsize = 21;
    if (k > 5) setsize += static_cast<long>(std::pow(4.0, std::ceil(std::log(k * 3.0) / std::log(4.0))));
    if (n <= setsize) {
      std::vector<T> pool = population;
      for (long i = 0; i < k; i++) {
        const long j = randbelow(n - i);
        result[i] = pool[j];
        pool[j] = pool[n - i - 1];
      }
    } else {
      std::set<long> selected;
      for (long i = 0; i < k; i++) {
        long j = randbelow(n);
        while (selected.count(j)) j = randbelow(n);
        selected.insert(j);
        result[i] = population[j];
      }
    }
    return result;
  }

 private:
  static constexpr int N = 624, M = 397;
  uint32_t mt_[N];
  int index_ = N + 1;

  void initGenrand(uint32_t s) {
    mt_[0] = s;
    for (index_ = 1; index_ < N; index_++) {
      mt_[index_] = 1812433253u * (mt_[index_ - 1] ^ (mt_[index_ - 1] >> 30)) + static_cast<uint32_t>(index_);
    }
  }

  void initByArray(const std::vector<uint32_t>& key) {
    initGenrand(19650218u);
    size_t i = 1, j = 0;
    for (size_t k = N > key.size() ? N : key.size(); k; k--) {
      mt_[i] = (mt_[i] ^ ((mt_[i - 1] ^ (mt_[i - 1] >> 30)) * 1664525u)) + key[j] + static_cast<uint32_t>(j);
      i++;
      j++;
      if (i >= N) {
        mt_[0] = mt_[N - 1];
        i = 1;
      }
      if (j >= key.size()) j = 0;
    }
    for (size_t k = N - 1; k; k--) {
      mt_[i] = (mt_[i] ^ ((mt_[i - 1] ^ (mt_[i - 1] >> 30)) * 1566083941u)) - static_cast<uint32_t>(i);
      i++;
      if (i >= N) {
        mt_[0] = mt_[N - 1];
        i = 1;
      }
    }
    mt_[0] = 0x80000000u;
  }

  uint32_t next() {
    static const uint32_t mag01[2] = {0x0u, 0x9908b0dfu};
    uint32_t y;
    if (index_ >= N) {
      int kk;
      for (kk = 0; kk < N - M; kk++) {
        y = (mt_[kk] & 0x80000000u) | (mt_[kk + 1] & 0x7fffffffu);
        mt_[kk] = mt_[kk + M] ^ (y >> 1) ^ mag01[y & 0x1u];
      }
      for (; kk < N - 1; kk++) {
        y = (mt_[kk] & 0x80000000u) | (mt_[kk + 1] & 0x7fffffffu);
        mt_[kk] = mt_[kk + (M - N)] ^ (y >> 1) ^ mag01[y & 0x1u];
      }
      y = (mt_[N - 1] & 0x80000000u) | (mt_[0] & 0x7fffffffu);
      mt_[N - 1] = mt_[M - 1] ^ (y >> 1) ^ mag01[y & 0x1u];
      index_ = 0;
    }
    y = mt_[index_++];
    y ^= (y >> 11);
    y ^= (y << 7) & 0x9d2c5680u;
    y ^= (y << 15) & 0xefc60000u;
    y ^= (y >> 18);
    return y;
  }
};
