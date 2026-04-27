; RUN: opt -passes='array-remapping,instcombine' -verify-each -S %s | FileCheck %s
;
; Overlapping accesses of different widths must not select different layouts.
; With a group size of 16 and 128 groups, byte offset 16 maps to byte
; offset 8 for eight-byte elements, but byte offset 1 for one-byte elements.
; All accesses must use the eight-byte layout and preserve offsets within it.

declare noalias ptr @malloc(i64) allockind("alloc,uninitialized") allocsize(0)

; CHECK-LABEL: define i32 @wide_store_byte_load(
; CHECK: store i64 42, ptr %ar.newptr, align 8
; CHECK: %ar.newptr1 = getelementptr i8, ptr %p, i64 8
; CHECK-NEXT: %v = load i8, ptr %ar.newptr1, align 1
define i32 @wide_store_byte_load() {
entry:
  %p = call ptr @malloc(i64 2048)
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %next, %loop ]
  %addr = getelementptr i8, ptr %p, i64 %i
  store i64 42, ptr %addr, align 8
  %next = add i64 %i, 16
  %more = icmp ult i64 %next, 2048
  br i1 %more, label %loop, label %exit

exit:
  %q = getelementptr i8, ptr %p, i64 16
  %v = load i8, ptr %q, align 1
  %r = zext i8 %v to i32
  ret i32 %r
}

; Check the reverse direction too, including a dynamic byte offset.
; CHECK-LABEL: define i8 @byte_store_wide_load(
; CHECK: %ar.subelem = and i64 %offset, 7
; CHECK: getelementptr i8, ptr {{.*}}, i64 %ar.subelem
; CHECK: store i8 42, ptr %ar.newptr1, align 1
; CHECK: %v = load i64, ptr %ar.newptr, align 8
define i8 @byte_store_wide_load(i64 %offset) {
entry:
  %p = call ptr @malloc(i64 2048)
  %byte = getelementptr i8, ptr %p, i64 %offset
  store i8 42, ptr %byte, align 1
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %next, %loop ]
  %addr = getelementptr i8, ptr %p, i64 %i
  %v = load i64, ptr %addr, align 8
  %next = add i64 %i, 16
  %more = icmp ult i64 %next, 2048
  br i1 %more, label %loop, label %exit

exit:
  %r = trunc i64 %v to i8
  ret i8 %r
}

; An affine byte access must retain its offset within the wide store.
; CHECK-LABEL: define i8 @affine_subelement(
; CHECK: store i64 578437695752307201, ptr %ar.newptr{{[0-9]*}}, align 8
; CHECK: getelementptr i8, ptr {{.*}}, i64 3
; CHECK: %v = load i8, ptr %ar.newptr{{[0-9]*}}, align 1
define i8 @affine_subelement() {
entry:
  %p = call ptr @malloc(i64 2048)
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %next, %loop ]
  %addr = getelementptr i8, ptr %p, i64 %i
  store i64 578437695752307201, ptr %addr, align 8
  %byte = getelementptr i8, ptr %addr, i64 3
  %v = load i8, ptr %byte, align 1
  %next = add i64 %i, 16
  %more = icmp ult i64 %next, 2048
  br i1 %more, label %loop, label %exit

exit:
  ret i8 %v
}

; CHECK-LABEL: define i32 @crossing_constant(
; CHECK-NOT: ar.
; CHECK: store i64 42, ptr %addr, align 8
; CHECK-NOT: ar.
; CHECK: %v = load i32, ptr %q, align 1
; CHECK-NOT: ar.
; CHECK: ret i32 %v
define i32 @crossing_constant() {
entry:
  %p = call ptr @malloc(i64 2048)
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %next, %loop ]
  %addr = getelementptr i8, ptr %p, i64 %i
  store i64 42, ptr %addr, align 8
  %next = add i64 %i, 16
  %more = icmp ult i64 %next, 2048
  br i1 %more, label %loop, label %exit

exit:
  %q = getelementptr i8, ptr %p, i64 6
  %v = load i32, ptr %q, align 1
  ret i32 %v
}

; CHECK-LABEL: define i32 @crossing_dynamic(
; CHECK-NOT: ar.
; CHECK: store i64 42, ptr %addr, align 8
; CHECK-NOT: ar.
; CHECK: %v = load i32, ptr %q, align 1
; CHECK-NOT: ar.
; CHECK: ret i32 %v
define i32 @crossing_dynamic(i64 %offset) {
entry:
  %p = call ptr @malloc(i64 2048)
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %next, %loop ]
  %addr = getelementptr i8, ptr %p, i64 %i
  store i64 42, ptr %addr, align 8
  %next = add i64 %i, 16
  %more = icmp ult i64 %next, 2048
  br i1 %more, label %loop, label %exit

exit:
  %q = getelementptr i8, ptr %p, i64 %offset
  %v = load i32, ptr %q, align 1
  ret i32 %v
}

; A dynamic four-byte access at offset 4 within an eight-byte element fits.
; CHECK-LABEL: define i32 @dynamic_subelement(
; CHECK: store i64 42, ptr %ar.newptr, align 8
; CHECK: getelementptr i8, ptr {{.*}}, i64 4
; CHECK: %v = load i32, ptr %ar.newptr{{[0-9]*}}, align 4
define i32 @dynamic_subelement(i64 %index) {
entry:
  %p = call ptr @malloc(i64 2048)
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %next, %loop ]
  %addr = getelementptr i8, ptr %p, i64 %i
  store i64 42, ptr %addr, align 8
  %next = add i64 %i, 16
  %more = icmp ult i64 %next, 2048
  br i1 %more, label %loop, label %exit

exit:
  %scaled = shl i64 %index, 4
  %offset = add i64 %scaled, 4
  %q = getelementptr i8, ptr %p, i64 %offset
  %v = load i32, ptr %q, align 4
  ret i32 %v
}
