// Check that the argument passing restrictions of a struct survive a PCH.

// RUN: %clang_cc1 -triple x86_64-apple-macosx11.0 -fobjc-arc -fobjc-runtime-has-weak -emit-pch -o %t.pch %s
// RUN: %clang_cc1 -triple x86_64-apple-macosx11.0 -fobjc-arc -fobjc-runtime-has-weak -include-pch %t.pch -emit-llvm -o - %s | FileCheck %s

#ifndef HEADER
#define HEADER

struct S { __weak id x; };

#else

// CHECK: declare void @callee(ptr
void callee(struct S);
void caller(struct S *p) { callee(*p); }

#endif
