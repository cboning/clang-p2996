// Check that expansion statements can be used from a PCH.

// RUN: %clang_cc1 -std=c++26 -freflection -fexpansion-statements -emit-pch -o %t.pch %s
// RUN: %clang_cc1 -std=c++26 -freflection -fexpansion-statements -include-pch %t.pch -emit-llvm-only -verify %s

// expected-no-diagnostics

#ifndef HEADER
#define HEADER

constexpr int init_list() {
  int result = 0;
  template for (auto x : {1, 2, 3})
    result += x;
  return result;
}

template <int... Vs>
constexpr int init_list_pack() {
  int result = 0;
  template for (auto x : {1, Vs...})
    result += x;
  return result;
}

struct Range {
  int a[2];
  constexpr const int *begin() const { return a; }
  constexpr const int *end() const { return a + 2; }
};
constexpr int iterable(int k) {
  int result = 0;
  template for (auto x : Range{{k, k + 1}})
    result += x;
  return result;
}

#else

static_assert(init_list() == 6);
static_assert(init_list_pack<4, 5>() == 10);
static_assert(iterable(3) == 7);
int run(int k) { return init_list() + init_list_pack<4, 5>() + iterable(k); }

#endif
