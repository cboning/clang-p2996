// RUN: %clang_cc1 -triple x86_64-linux-gnu -std=c++26 -freflection -fexpansion-statements -emit-llvm -o - %s | FileCheck %s

// The range variable of an iterable expansion must be emitted when the
// expansion variable is not constexpr: the elements are read at run time.

struct Arr {
  int a[2];
  constexpr const int *begin() const { return a; }
  constexpr const int *end() const { return a + 2; }
};

void use(int);

// CHECK-LABEL: define {{.*}}void @_Z7runtimei(
// CHECK: %[[RANGE:__range[0-9]*]] = alloca %struct.Arr
// CHECK: call {{.*}} @_ZNK3Arr5beginEv(ptr {{.*}}%[[RANGE]])
// CHECK: call {{.*}} @_ZNK3Arr5beginEv(ptr {{.*}}%[[RANGE]])
void runtime(int k) {
  template for (auto x : Arr{{k, k + 1}})
    use(x);
}

// CHECK-LABEL: define {{.*}}void @_Z12compile_timev(
// CHECK-NOT: __range
// CHECK: call void @_Z3usei(i32 noundef
// CHECK-NOT: __range
// CHECK: ret void
void compile_time() {
  template for (constexpr auto x : Arr{{4, 5}})
    use(x);
}

int storage[1];
struct Empty {
  constexpr const int *begin() const { return storage; }
  constexpr const int *end() const { return storage; }
};
Empty make_range();

// The range is evaluated once even if there is nothing to expand.
// CHECK-LABEL: define {{.*}}void @_Z11empty_rangev(
// CHECK: call {{.*}}@_Z10make_rangev(
// CHECK-NOT: @_Z10make_rangev
// CHECK: ret void
void empty_range() {
  template for (auto x : make_range())
    use(x);
}
