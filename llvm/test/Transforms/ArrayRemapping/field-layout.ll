; RUN: opt -passes='array-remapping,instcombine' -verify-each -S %s | FileCheck %s
; RUN: opt -passes='array-remapping,function(instcombine,loop-vectorize,instcombine)' -force-vector-width=4 -force-vector-interleave=1 -verify-each -S %s | FileCheck %s --check-prefix=VEC
;
; A 160-byte LBM cell has double fields and an independent i32 flags field.
; Keep the doubles intact while packing flags, including their byte accesses.
; Alignment on the original eight-byte slots must not survive packing.

declare noalias ptr @malloc(i64) allockind("alloc,uninitialized") allocsize(0)

define i8 @packed_flags() {
; VEC-LABEL: define i8 @packed_flags(
; VEC: store <4 x double> {{.*}}, align 8
; VEC: store <4 x i32> splat (i32 42), ptr {{.*}}, align 4
; CHECK-LABEL: define i8 @packed_flags(
; CHECK: [[FLAGS:%.*]] = shl nuw nsw i64 %indvar, 2
; CHECK: store double 1.000000e+00, ptr {{.*}}, align 8
; CHECK: [[CELL:%.*]] = getelementptr i8, ptr %p, i64 [[FLAGS]]
; CHECK: [[FLAG:%.*]] = getelementptr i8, ptr [[CELL]], i64 2432
; CHECK: store i32 42, ptr [[FLAG]], align 4
; CHECK: [[BYTE:%.*]] = getelementptr i8, ptr %p, i64 2437
; CHECK: load i8, ptr [[BYTE]], align 1
entry:
  %p = call ptr @malloc(i64 2560)
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %next, %loop ]
  %value = getelementptr inbounds i8, ptr %p, i64 %i
  store double 1.0, ptr %value, align 8
  %flag = getelementptr inbounds i8, ptr %value, i64 152
  store i32 42, ptr %flag, align 8
  %next = add nuw nsw i64 %i, 160
  %more = icmp ult i64 %next, 2560
  br i1 %more, label %loop, label %exit

exit:
  %byte = getelementptr i8, ptr %p, i64 313
  %v = load i8, ptr %byte, align 1
  ret i8 %v
}

; Even an access outside the initializing loop must prevent splitting an
; overlapping eight-byte field. Its low four bytes cannot be packed separately.
define i64 @overlapping_flags() {
; CHECK-LABEL: define i64 @overlapping_flags(
; CHECK: [[FLAGS:%.*]] = shl nuw nsw i64 %indvar, 3
; CHECK: [[CELL:%.*]] = getelementptr i8, ptr %p, i64 [[FLAGS]]
; CHECK: [[FLAG:%.*]] = getelementptr i8, ptr [[CELL]], i64 2432
; CHECK: store i32 42, ptr [[FLAG]], align 8
; CHECK: [[WIDE:%.*]] = getelementptr i8, ptr %p, i64 2440
; CHECK: load i64, ptr [[WIDE]], align 8
entry:
  %p = call ptr @malloc(i64 2560)
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %next, %loop ]
  %value = getelementptr inbounds i8, ptr %p, i64 %i
  store double 1.0, ptr %value, align 8
  %flag = getelementptr inbounds i8, ptr %value, i64 152
  store i32 42, ptr %flag, align 8
  %next = add nuw nsw i64 %i, 160
  %more = icmp ult i64 %next, 2560
  br i1 %more, label %loop, label %exit

exit:
  %wide = getelementptr i8, ptr %p, i64 312
  %v = load i64, ptr %wide, align 8
  ret i64 %v
}

; An arbitrary byte access could refer to either the doubles or the flags.
; Retain the uniform layout for all accesses, even though the byte fits within
; any element. Do not rely on a constant GEP suffix to identify its field.
define i8 @unknown_field(i64 %offset) {
; CHECK-LABEL: define i8 @unknown_field(
; CHECK: [[FLAGS:%.*]] = shl nuw nsw i64 %indvar, 3
; CHECK: [[CELL:%.*]] = getelementptr i8, ptr %p, i64 [[FLAGS]]
; CHECK: [[FLAG:%.*]] = getelementptr i8, ptr [[CELL]], i64 2432
; CHECK: store i32 42, ptr [[FLAG]], align 8
; CHECK: %ar.subelem = and i64 %offset, 7
entry:
  %p = call ptr @malloc(i64 2560)
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %next, %loop ]
  %value = getelementptr inbounds i8, ptr %p, i64 %i
  store double 1.0, ptr %value, align 8
  %flag = getelementptr inbounds i8, ptr %value, i64 152
  store i32 42, ptr %flag, align 8
  %next = add nuw nsw i64 %i, 160
  %more = icmp ult i64 %next, 2560
  br i1 %more, label %loop, label %exit

exit:
  %dynamic = getelementptr i8, ptr %p, i64 %offset
  %byte = getelementptr i8, ptr %dynamic, i64 152
  %v = load i8, ptr %byte, align 1
  ret i8 %v
}

; Width alone is insufficient: the two-byte load straddles a four-byte boundary
; within the flags slot, so that slot must retain its eight-byte layout.
define i16 @crossing_subdivision() {
; CHECK-LABEL: define i16 @crossing_subdivision(
; CHECK: [[FLAGS:%.*]] = shl nuw nsw i64 %indvar, 3
; CHECK: [[CELL:%.*]] = getelementptr i8, ptr %p, i64 [[FLAGS]]
; CHECK: [[FLAG:%.*]] = getelementptr i8, ptr [[CELL]], i64 2432
; CHECK: store i32 42, ptr [[FLAG]], align 8
; CHECK: [[PART:%.*]] = getelementptr i8, ptr %p, i64 2443
; CHECK: load i16, ptr [[PART]], align 1
entry:
  %p = call ptr @malloc(i64 2560)
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %next, %loop ]
  %value = getelementptr inbounds i8, ptr %p, i64 %i
  store double 1.0, ptr %value, align 8
  %flag = getelementptr inbounds i8, ptr %value, i64 152
  store i32 42, ptr %flag, align 8
  %next = add nuw nsw i64 %i, 160
  %more = icmp ult i64 %next, 2560
  br i1 %more, label %loop, label %exit

exit:
  %part = getelementptr i8, ptr %p, i64 315
  %v = load i16, ptr %part, align 1
  ret i16 %v
}

; Dynamic cell indices are fine if their field is provable. A byte in the
; flags must use the flags' four-byte layout, including in the non-affine path.
define i8 @dynamic_cell(i64 %index) {
; CHECK-LABEL: define i8 @dynamic_cell(
; CHECK: [[FLAGS:%.*]] = shl nuw nsw i64 %indvar, 2
; CHECK: [[CELL:%.*]] = getelementptr i8, ptr %p, i64 [[FLAGS]]
; CHECK: [[FLAG:%.*]] = getelementptr i8, ptr [[CELL]], i64 1024
; CHECK: store i32 42, ptr [[FLAG]], align 4
; CHECK: [[SCALED:%.*]] = shl i64 %index, 2
; CHECK: [[OFFSET:%.*]] = and i64 [[SCALED]], 508
; CHECK: [[BASE:%.*]] = getelementptr i8, ptr %p, i64 [[OFFSET]]
; CHECK: [[BYTE:%.*]] = getelementptr i8, ptr [[BASE]], i64 1025
; CHECK: load i8, ptr [[BYTE]], align 1
entry:
  %p = call ptr @malloc(i64 2048)
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %next, %loop ]
  %value = getelementptr inbounds i8, ptr %p, i64 %i
  store double 1.0, ptr %value, align 8
  %flag = getelementptr inbounds i8, ptr %value, i64 8
  store i32 42, ptr %flag, align 8
  %next = add nuw nsw i64 %i, 16
  %more = icmp ult i64 %next, 2048
  br i1 %more, label %loop, label %exit

exit:
  %bounded = and i64 %index, 127
  %cell = mul nuw nsw i64 %bounded, 16
  %offset = add nuw nsw i64 %cell, 9
  %byte = getelementptr i8, ptr %p, i64 %offset
  %v = load i8, ptr %byte, align 1
  ret i8 %v
}

@src = internal global ptr null
@dst = internal global ptr null

; Both sibling allocations and accesses through interior global pointers must
; use the same layout. The interior offset is one cell, to exercise the change
; from an eight-byte source stride to a four-byte flags stride.
define i32 @swapped_grids() {
; CHECK-LABEL: define i32 @swapped_grids(
; CHECK: store double 1.000000e+00, ptr {{.*}}, align 8
; CHECK: store double 2.000000e+00, ptr {{.*}}, align 8
; CHECK: store i32 42, ptr {{.*}}, align 4
; CHECK: store i32 43, ptr {{.*}}, align 4
; CHECK: [[FLAG:%.*]] = getelementptr i8, ptr %d, i64 2276
; CHECK: load i32, ptr [[FLAG]], align 4
; VEC-LABEL: define i32 @swapped_grids(
; VEC: store <4 x i32> splat (i32 42), ptr {{.*}}, align 4
; VEC: store <4 x i32> splat (i32 43), ptr {{.*}}, align 4
entry:
  %a = call ptr @malloc(i64 2560)
  %b = call ptr @malloc(i64 2560)
  %a.interior = getelementptr i8, ptr %a, i64 160
  %b.interior = getelementptr i8, ptr %b, i64 160
  store ptr %a.interior, ptr @src
  store ptr %b.interior, ptr @dst
  br label %init

init:
  %i = phi i64 [ 0, %entry ], [ %next, %init ]
  %av = getelementptr inbounds i8, ptr %a, i64 %i
  %bv = getelementptr inbounds i8, ptr %b, i64 %i
  store double 1.0, ptr %av, align 8
  store double 2.0, ptr %bv, align 8
  %af = getelementptr inbounds i8, ptr %av, i64 152
  %bf = getelementptr inbounds i8, ptr %bv, i64 152
  store i32 42, ptr %af, align 8
  store i32 43, ptr %bf, align 8
  %next = add nuw nsw i64 %i, 160
  %more = icmp ult i64 %next, 2560
  br i1 %more, label %init, label %swap

swap:
  %s = load ptr, ptr @src
  %d = load ptr, ptr @dst
  store ptr %d, ptr @src
  store ptr %s, ptr @dst
  %grid = load ptr, ptr @src
  %flag = getelementptr i8, ptr %grid, i64 152
  %v = load i32, ptr %flag, align 8
  ret i32 %v
}
