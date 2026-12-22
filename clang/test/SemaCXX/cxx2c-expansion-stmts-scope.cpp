// RUN: %clang_cc1 -std=c++26 -freflection -fexpansion-statements -fsyntax-only -verify %s

// Names declared in the header of a loop can't be redeclared in the outermost
// block of its body. This applies to ordinary loops and expansion statements.

void ordinary(int (&arr)[3]) {
  for (int i = 0; i < 3; ++i) { // expected-note {{previous definition is here}}
    int i = 0;                  // expected-error {{redefinition of 'i'}}
  }
  for (int x : arr) { // expected-note {{previous definition is here}}
    int x = 0;        // expected-error {{redefinition of 'x'}}
  }
}

void expansion() {
  template for (auto x : {1, 2}) { // expected-note {{previous definition is here}}
    int x = 0;                     // expected-error {{redefinition of 'x'}}
  }
}

// A lambda in the header is not part of the expanded body, so it is not
// dependent.
struct Range {
  int a[2];
  constexpr const int *begin() const { return a; }
  constexpr const int *end() const { return a + 2; }
};
constexpr int lambda_in_header() {
  int sum = 0;
  template for (constexpr auto x : [] { return Range{{3, 4}}; }())
    sum += x;
  return sum;
}
static_assert(lambda_in_header() == 7);
