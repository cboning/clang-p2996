// Check that a class template specialization which is named in one module and
// instantiated in another is still consteval-only when it is loaded from both.

// RUN: rm -rf %t && mkdir -p %t
// RUN: split-file %s %t
// RUN: %clang_cc1 -std=c++26 -freflection -emit-module-interface %t/A.cppm -o %t/A.pcm
// RUN: %clang_cc1 -std=c++26 -freflection -emit-module-interface %t/B.cppm -fmodule-file=A=%t/A.pcm -o %t/B.pcm
// RUN: %clang_cc1 -std=c++26 -freflection -fsyntax-only -verify %t/use.cpp -fmodule-file=A=%t/A.pcm -fmodule-file=B=%t/B.pcm

//--- A.cppm
export module A;
export template <class T> struct Box { T v; };
export using BoxedInfo = Box<decltype(^^int)>;

//--- B.cppm
export module B;
export import A;
static_assert(sizeof(BoxedInfo) > 0);
static_assert(__is_consteval_only(BoxedInfo));

//--- use.cpp
// expected-no-diagnostics
import B;
static_assert(sizeof(BoxedInfo) > 0);
static_assert(__is_consteval_only(BoxedInfo));
