// RUN: %clang_cc1 -std=c++26 -freflection -fsyntax-only -verify %s

// The body of a consteval block is an immediate function context.

consteval {
  if consteval {} // expected-warning {{consteval if is always true in an immediate context}}
}

struct S {
  consteval {
    if consteval {} // expected-warning {{consteval if is always true in an immediate context}}
  }
};

void fn() {
  consteval {
    if consteval {} // expected-warning {{consteval if is always true in an immediate context}}
  }
}
