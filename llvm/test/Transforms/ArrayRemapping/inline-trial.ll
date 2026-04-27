; RUN: opt -passes='array-remapping,verify' -S %s | FileCheck %s --implicit-check-not=.remap.trial
; RUN: opt -passes='array-remapping,verify' -array-remapping-inline-budget=0 -S %s | FileCheck %s --check-prefix=OFF
; RUN: opt -passes='array-remapping,verify' -array-remapping-inline-growth=1 -S %s | FileCheck %s --check-prefix=OFF

declare noalias ptr @malloc(i64) allockind("alloc,uninitialized") allocsize(0)
declare void @escape(ptr)
@slot = internal global ptr null
@shared = internal global ptr null

define internal void @fields(ptr %p) {
entry:
  br label %loop
loop:
  %i = phi i64 [ 0, %entry ], [ %next, %loop ]
  %a = getelementptr i64, ptr %p, i64 %i
  %b = getelementptr i64, ptr %a, i64 1
  %v = load i64, ptr %a
  store i64 %v, ptr %b
  %next = add nuw i64 %i, 2
  %again = icmp ult i64 %next, 256
  br i1 %again, label %loop, label %done
done:
  ret void
}

define internal void @wrapper(ptr %p) {
  call void @fields(ptr %p)
  ret void
}

; Both uses of the grid must be exposed, including the nested one. Ordinary
; calls on unrelated data can keep using the out-of-line implementation.
define void @nested(ptr %other) {
; CHECK-LABEL: define void @nested(
; CHECK-NOT: call void @wrapper
; CHECK: ar.newptr
; CHECK: call void @fields(ptr %other)
; CHECK-NEXT: ret void
; OFF-LABEL: define void @nested(
; OFF: call void @wrapper(ptr %p)
  %p = call ptr @malloc(i64 2048)
  store ptr %p, ptr @slot
  call void @wrapper(ptr %p)
  %q = load ptr, ptr @slot
  call void @fields(ptr %q)
  call void @fields(ptr %other)
  ret void
}

define internal void @bad_wrapper(ptr %p) {
  call void @escape(ptr %p)
  ret void
}

; A nested escape makes the whole trial fail. No partial inline is committed.
define void @reject_nested() {
; CHECK-LABEL: define void @reject_nested()
; CHECK-NEXT: %p = call ptr @malloc(i64 2048)
; CHECK-NEXT: call void @fields(ptr %p)
; CHECK-NEXT: call void @bad_wrapper(ptr %p)
; CHECK-NEXT: ret void
  %p = call ptr @malloc(i64 2048)
  call void @fields(ptr %p)
  call void @bad_wrapper(ptr %p)
  ret void
}

define void @reject_noinline() {
; CHECK-LABEL: define void @reject_noinline()
; CHECK: call void @fields(ptr %p)
  %p = call ptr @malloc(i64 2048)
  call void @fields(ptr %p) noinline
  ret void
}

define void @reject_shared_slot() {
; CHECK-LABEL: define void @reject_shared_slot()
; CHECK: call void @fields(ptr %p)
  %p = call ptr @malloc(i64 2048)
  store ptr %p, ptr @shared
  call void @fields(ptr %p)
  ret void
}

define i64 @read_shared() {
  %q = load ptr, ptr @shared
  %v = load i64, ptr %q
  ret i64 %v
}

define void @reject_indirect(ptr %callee) {
; CHECK-LABEL: define void @reject_indirect(
; CHECK: call void @fields(ptr %p)
; CHECK-NEXT: call void %callee(ptr %p)
  %p = call ptr @malloc(i64 2048)
  call void @fields(ptr %p)
  call void %callee(ptr %p)
  ret void
}

; Exposing the pointer uses is insufficient if the layout check fails.
define internal void @one_field(ptr %p) {
entry:
  br label %loop
loop:
  %i = phi i64 [ 0, %entry ], [ %next, %loop ]
  %a = getelementptr i64, ptr %p, i64 %i
  store i64 %i, ptr %a
  %next = add nuw i64 %i, 1
  %again = icmp ult i64 %next, 256
  br i1 %again, label %loop, label %done
done:
  ret void
}

define void @reject_identity_layout() {
; CHECK-LABEL: define void @reject_identity_layout()
; CHECK: call void @one_field(ptr %p)
; CHECK-NEXT: ret void
  %p = call ptr @malloc(i64 2048)
  call void @one_field(ptr %p)
  ret void
}

; Committing the first trial replaces the allocation instruction for the second.
define void @two_groups() {
; CHECK-LABEL: define void @two_groups()
; CHECK: %a = call ptr @malloc(i64 2048)
; CHECK-NOT: call void @fields
; CHECK: ar.newptr
; CHECK: %b = call ptr @malloc(i64 2048)
; CHECK-NOT: call void @fields
; CHECK: ar.newptr
; CHECK: ret void
  %a = call ptr @malloc(i64 2048)
  call void @fields(ptr %a)
  %b = call ptr @malloc(i64 2048)
  call void @fields(ptr %b)
  ret void
}

; All explicit uses of this slot are in one function, but a call between the
; store and the load can re-enter the function and overwrite the slot.
@reentrant_slot = internal global ptr null

define void @reentrant(i1 %again) {
; CHECK-LABEL: define void @reentrant(
; CHECK: %q = load ptr, ptr @reentrant_slot
; CHECK-NEXT: call void @fields(ptr %q)
entry:
  %p = call ptr @malloc(i64 2048)
  store ptr %p, ptr @reentrant_slot
  br i1 %again, label %reenter, label %use

reenter:
  call void @reentrant(i1 false)
  br label %use

use:
  %q = load ptr, ptr @reentrant_slot
  call void @fields(ptr %q)
  ret void
}

define internal void @cycle_a(ptr %p) {
  call void @cycle_b(ptr %p)
  ret void
}

define internal void @cycle_b(ptr %p) {
  call void @cycle_a(ptr %p)
  ret void
}

define void @reject_recursive() {
; CHECK-LABEL: define void @reject_recursive()
; CHECK: call void @fields(ptr %p)
; CHECK-NEXT: call void @cycle_a(ptr %p)
  %p = call ptr @malloc(i64 2048)
  call void @fields(ptr %p)
  call void @cycle_a(ptr %p)
  ret void
}
