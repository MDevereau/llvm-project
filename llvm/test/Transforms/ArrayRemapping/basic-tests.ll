; REQUIRES: asserts
; RUN: opt -passes=array-remapping -debug-only=array-remapping -S < %s 2>&1| FileCheck %s

define void @test_simple() {
; CHECK-LABEL: Found Allocation
; CHECK: Safe to perform ArrayRemapping on Allocation
entry:
  %p = tail call dereferenceable_or_null(2048) ptr @malloc(i64 2048)
  br label %loop

loop:
  %iv = phi i64 [ 0, %entry ], [ %iv.next, %loop ]
  %addr1 = getelementptr inbounds i64, ptr %p, i64 %iv
  %val1 = load i8, ptr %addr1, align 8
  %iv.add = add i64 %iv, 1
  %addr2 = getelementptr inbounds i64, ptr %p, i64 %iv.add
  %val2 = load i8, ptr %addr2, align 8
  %iv.next = add i64 %iv, 2
  %cond = icmp ult i64 %iv.next, 2048
  br i1 %cond, label %loop, label %exit

exit:
  ret void
}

@G1 = internal global ptr null, align 8
@G2 = internal global ptr null, align 8
define void @test_pointer_swap_no_sibling() {
; CHECK-LABEL: Found Allocation
; CHECK: Not safe to perform ArrayRemapping on Allocation
entry:
  %raw1 = tail call dereferenceable_or_null(2048) ptr @malloc(i64 2048)
  store ptr %raw1, ptr @G1, align 8

  ; swap: G2 = G1; G1 = G2;
  %t0 = load ptr, ptr @G1, align 8
  %t1 = load ptr, ptr @G2, align 8
  store ptr %t0, ptr @G2, align 8
  store ptr %t1, ptr @G1, align 8

  %p = load ptr, ptr @G1, align 8
  br label %loop

loop:
  %iv = phi i64 [ 0, %entry ], [ %iv.next, %loop ]
  %addr1 = getelementptr inbounds i64, ptr %p, i64 %iv
  %val1 = load i8, ptr %addr1, align 8
  %iv.add = add i64 %iv, 1
  %addr2 = getelementptr inbounds i64, ptr %p, i64 %iv.add
  %val2 = load i8, ptr %addr2, align 8
  %iv.next = add i64 %iv, 2
  %cond = icmp ult i64 %iv.next, 2048
  br i1 %cond, label %loop, label %exit

exit:
  ret void
}

@G3 = internal global ptr null, align 8
@G4 = internal global ptr null, align 8
define void @test_pointer_swap_one_sibling_safe() {
; CHECK-LABEL: Found Allocation
; CHECK: Safe to perform ArrayRemapping on Allocation 'raw1'
; CHECK-LABEL: Found Allocation
; CHECK: Allocation 'raw2' already encountered as Sibling of Allocation 'raw1'
entry:
  %raw1 = tail call dereferenceable_or_null(2048) ptr @malloc(i64 2048)
  %raw2 = tail call dereferenceable_or_null(2048) ptr @malloc(i64 2048)
  store ptr %raw1, ptr @G3, align 8
  %base1 = getelementptr inbounds i8, ptr %raw1, i64 128
  store ptr %base1, ptr @G3, align 8
  store ptr %raw2, ptr @G4, align 8
  %base2 = getelementptr inbounds i8, ptr %raw2, i64 128
  store ptr %base2, ptr @G4, align 8

  ; swap: G4 = G3; G3 = G4;
  %t0 = load ptr, ptr @G3, align 8
  %t1 = load ptr, ptr @G4, align 8
  store ptr %t0, ptr @G4, align 8
  store ptr %t1, ptr @G3, align 8

  %p = load ptr, ptr @G3, align 8
  br label %loop

loop:
  %iv = phi i64 [ 0, %entry ], [ %iv.next, %loop ]
  %addr1 = getelementptr inbounds i64, ptr %p, i64 %iv
  %val1 = load i8, ptr %addr1, align 8
  %iv.add = add i64 %iv, 1
  %addr2 = getelementptr inbounds i64, ptr %p, i64 %iv.add
  %val2 = load i8, ptr %addr2, align 8
  %iv.next = add i64 %iv, 2
  %cond = icmp ult i64 %iv.next, 2048
  br i1 %cond, label %loop, label %exit

exit:
  store ptr null, ptr @G3, align 8
  ret void
}

@G3_1 = internal global ptr null, align 8
@G4_1 = internal global ptr null, align 8
define void @test_pointer_swap_one_sibling_unsafe() {
; CHECK-LABEL: Found Allocation
; CHECK: Not safe to perform ArrayRemapping on Allocation 'raw1'
; CHECK-LABEL: Found Allocation
; CHECK: Allocation 'raw2' already encountered as Sibling of Allocation 'raw1'
entry:
  %raw1 = tail call dereferenceable_or_null(2048) ptr @malloc(i64 2048)
  %raw2 = tail call dereferenceable_or_null(2048) ptr @malloc(i64 2048)
  store ptr %raw1, ptr @G3_1, align 8
  store ptr %raw2, ptr @G4_1, align 8

  call void @unsafe_call(ptr %raw2)

  ; swap: G4_1 = G3_1; G3_1 = G4_1;
  %t0 = load ptr, ptr @G3_1, align 8
  %t1 = load ptr, ptr @G4_1, align 8
  store ptr %t0, ptr @G4_1, align 8
  store ptr %t1, ptr @G3_1, align 8

  %p = load ptr, ptr @G3_1, align 8
  br label %loop

loop:
  %iv = phi i64 [ 0, %entry ], [ %iv.next, %loop ]
  %addr1 = getelementptr inbounds i64, ptr %p, i64 %iv
  %val1 = load i8, ptr %addr1, align 8
  %iv.add = add i64 %iv, 1
  %addr2 = getelementptr inbounds i64, ptr %p, i64 %iv.add
  %val2 = load i8, ptr %addr2, align 8
  %iv.next = add i64 %iv, 2
  %cond = icmp ult i64 %iv.next, 2048
  br i1 %cond, label %loop, label %exit

exit:
  ret void
}

@G3_2 = internal global ptr null, align 8
@G4_2 = internal global ptr null, align 8
define void @test_pointer_swap_size_mismatch() {
; CHECK-LABEL: Found Allocation
; CHECK: Not safe to perform ArrayRemapping on Allocation
; CHECK-LABEL: Found Allocation
; CHECK: Not safe to perform ArrayRemapping on Allocation
entry:
  %raw1 = tail call dereferenceable_or_null(2048) ptr @malloc(i64 2048)
  %raw2 = tail call dereferenceable_or_null(4096) ptr @malloc(i64 4096)
  store ptr %raw1, ptr @G3_2, align 8
  store ptr %raw2, ptr @G4_2, align 8

  ; swap: G4_2 = G3_2; G3_2 = G4_2;
  %t0 = load ptr, ptr @G3_2, align 8
  %t1 = load ptr, ptr @G4_2, align 8
  store ptr %t0, ptr @G4_2, align 8
  store ptr %t1, ptr @G3_2, align 8

  %p = load ptr, ptr @G3_2, align 8
  br label %loop

loop:
  %iv = phi i64 [ 0, %entry ], [ %iv.next, %loop ]
  %addr1 = getelementptr inbounds i64, ptr %p, i64 %iv
  %val1 = load i8, ptr %addr1, align 8
  %iv.add = add i64 %iv, 1
  %addr2 = getelementptr inbounds i64, ptr %p, i64 %iv.add
  %val2 = load i8, ptr %addr2, align 8
  %iv.next = add i64 %iv, 2
  %cond = icmp ult i64 %iv.next, 2048
  br i1 %cond, label %loop, label %exit

exit:
  ret void
}

@G5 = internal global ptr null, align 8
@G6 = internal global ptr null, align 8
@G7 = internal global ptr null, align 8
define void @test_pointer_swap_too_many_siblings() {
; CHECK-LABEL: Found Allocation
; CHECK: Not safe to perform ArrayRemapping on Allocation
; CHECK-LABEL: Found Allocation
; CHECK: Allocation 'raw2' already encountered as Sibling of Allocation 'raw1'
entry:
  %raw1 = tail call dereferenceable_or_null(2048) ptr @malloc(i64 2048)
  %raw2 = tail call dereferenceable_or_null(2048) ptr @malloc(i64 2048)
  %raw3 = tail call dereferenceable_or_null(2048) ptr @malloc(i64 2048)
  store ptr %raw1, ptr @G5, align 8
  store ptr %raw2, ptr @G6, align 8
  store ptr %raw3, ptr @G7, align 8

  ; swap: G6 = G5; G5 = G6;
  %t0 = load ptr, ptr @G5, align 8
  %t1 = load ptr, ptr @G6, align 8
  store ptr %t0, ptr @G6, align 8
  store ptr %t1, ptr @G5, align 8

  ; swap: G7 = G5; G5 = G7;
  %t2 = load ptr, ptr @G5, align 8
  %t3 = load ptr, ptr @G7, align 8
  store ptr %t2, ptr @G7, align 8
  store ptr %t3, ptr @G5, align 8

  %p = load ptr, ptr @G5, align 8
  br label %loop

loop:
  %iv = phi i64 [ 0, %entry ], [ %iv.next, %loop ]
  %addr1 = getelementptr inbounds i64, ptr %p, i64 %iv
  %val1 = load i8, ptr %addr1, align 8
  %iv.add = add i64 %iv, 1
  %addr2 = getelementptr inbounds i64, ptr %p, i64 %iv.add
  %val2 = load i8, ptr %addr2, align 8
  %iv.next = add i64 %iv, 2
  %cond = icmp ult i64 %iv.next, 2048
  br i1 %cond, label %loop, label %exit

exit:
  ret void
}

; The global is fed by multiple stores with different offsets, but only one of
; these stores is the reaching store of a load, so we are safe.
@G_multiple_offsets_safe = internal global ptr null, align 8
define void @test_pointer_offset_multiple_offsets_safe() {
; CHECK-LABEL: Found Allocation in Fn 'test_pointer_offset_multiple_offsets_safe'
; CHECK: Safe to perform ArrayRemapping on Allocation
entry:
  %raw = tail call dereferenceable_or_null(2048) ptr @malloc(i64 2048)
  store ptr %raw, ptr @G_multiple_offsets_safe, align 8
  %off0 = getelementptr inbounds i8, ptr %raw, i64 64
  store ptr %off0, ptr @G_multiple_offsets_safe, align 8
  %off1 = getelementptr inbounds i8, ptr %raw, i64 128
  store ptr %off1, ptr @G_multiple_offsets_safe, align 8
  %ptr = load ptr, ptr @G_multiple_offsets_safe, align 8
  br label %loop

loop:
  %iv = phi i64 [ 0, %entry ], [ %iv.next, %loop ]
  %addr = getelementptr inbounds i8, ptr %ptr, i64 %iv
  %val = load i8, ptr %addr, align 1
  %iv.next = add i64 %iv, 1
  %cond = icmp ult i64 %iv.next, 8
  br i1 %cond, label %loop, label %exit

exit:
  ret void
}

@G_conflict = internal global ptr null, align 8
define void @test_pointer_offset_conflict() {
; CHECK-LABEL: Found Allocation in Fn 'test_pointer_offset_conflict'
; CHECK: Not safe to perform ArrayRemapping on Allocation
entry:
  %raw = tail call dereferenceable_or_null(2048) ptr @malloc(i64 2048)
  store ptr %raw, ptr @G_conflict, align 8

  %off0 = getelementptr inbounds i8, ptr %raw, i64 64
  store ptr %off0, ptr @G_conflict, align 8
  %ptr0 = load ptr, ptr @G_conflict, align 8

  %off1 = getelementptr inbounds i8, ptr %raw, i64 128
  store ptr %off1, ptr @G_conflict, align 8
  %ptr1 = load ptr, ptr @G_conflict, align 8

  br label %loop

loop:
  %iv = phi i64 [ 0, %entry ], [ %iv.next, %loop ]
  %addr0 = getelementptr inbounds i8, ptr %ptr0, i64 %iv
  %addr1 = getelementptr inbounds i8, ptr %ptr1, i64 %iv
  %val0 = load i8, ptr %addr0, align 1
  %val1 = load i8, ptr %addr1, align 1
  %iv.next = add i64 %iv, 1
  %cond = icmp ult i64 %iv.next, 8
  br i1 %cond, label %loop, label %exit

exit:
  ret void
}

@G_zero_conflict = internal global ptr null, align 8
define void @test_pointer_offset_zero_conflict() {
; CHECK-LABEL: Found Allocation in Fn 'test_pointer_offset_zero_conflict'
; CHECK: Not safe to perform ArrayRemapping on Allocation
entry:
  %raw = tail call dereferenceable_or_null(2048) ptr @malloc(i64 2048)
  %off = getelementptr inbounds i8, ptr %raw, i64 64
  store ptr %off, ptr @G_zero_conflict, align 8
  %ptr1 = load ptr, ptr @G_zero_conflict, align 8
  store ptr %raw, ptr @G_zero_conflict, align 8
  %ptr0 = load ptr, ptr @G_zero_conflict, align 8
  br label %loop

loop:
  %iv = phi i64 [ 0, %entry ], [ %iv.next, %loop ]
  %addr0 = getelementptr inbounds i64, ptr %ptr0, i64 %iv
  %addr1 = getelementptr inbounds i64, ptr %ptr1, i64 %iv
  %val0 = load i8, ptr %addr0, align 1
  %val1 = load i8, ptr %addr1, align 1
  %iv.next = add i64 %iv, 2
  %cond = icmp ult i64 %iv.next, 128
  br i1 %cond, label %loop, label %exit

exit:
  ret void
}

@G_indirect_call = internal global ptr null, align 8
define void @test_indirect_call_clobber(ptr %fp) {
; CHECK-LABEL: Found Allocation in Fn 'test_indirect_call_clobber'
; CHECK: Not safe to perform ArrayRemapping on Allocation
entry:
  %raw = tail call dereferenceable_or_null(2048) ptr @malloc(i64 2048)
  store ptr %raw, ptr @G_indirect_call, align 8
  call void %fp()
  %ptr = load ptr, ptr @G_indirect_call, align 8
  br label %loop

loop:
  %iv = phi i64 [ 0, %entry ], [ %iv.next, %loop ]
  %addr = getelementptr inbounds i64, ptr %ptr, i64 %iv
  %val = load i8, ptr %addr, align 1
  %iv.next = add i64 %iv, 2
  %cond = icmp ult i64 %iv.next, 128
  br i1 %cond, label %loop, label %exit

exit:
  ret void
}

@G_indirect_call2 = internal global ptr null, align 8
define void @test_indirect_call_printf() {
; CHECK-LABEL: Found Allocation in Fn 'test_indirect_call_printf'
; CHECK: Manually marking call as safe
entry:
  %raw = tail call dereferenceable_or_null(2048) ptr @malloc(i64 2048)
  store ptr %raw, ptr @G_indirect_call2, align 8
  call void @printf()
  %ptr = load ptr, ptr @G_indirect_call2, align 8
  br label %loop

loop:
  %iv = phi i64 [ 0, %entry ], [ %iv.next, %loop ]
  %addr = getelementptr inbounds i64, ptr %ptr, i64 %iv
  %val = load i8, ptr %addr, align 1
  %iv.next = add i64 %iv, 2
  %cond = icmp ult i64 %iv.next, 128
  br i1 %cond, label %loop, label %exit

exit:
  ret void
}

@G_null = internal global ptr null, align 8
define void @test_pointer_offset_null_dominates() {
; CHECK-LABEL: Found Allocation in Fn 'test_pointer_offset_null_dominates'
; CHECK: Not safe to perform ArrayRemapping on Allocation
entry:
  %raw = tail call dereferenceable_or_null(2048) ptr @malloc(i64 2048)
  store ptr %raw, ptr @G_null, align 8
  store ptr null, ptr @G_null, align 8
  %ptr = load ptr, ptr @G_null, align 8
  br label %loop

loop:
  %iv = phi i64 [ 0, %entry ], [ %iv.next, %loop ]
  %addr = getelementptr inbounds i8, ptr %ptr, i64 %iv
  %val = load i8, ptr %addr, align 1
  %iv.next = add i64 %iv, 1
  %cond = icmp ult i64 %iv.next, 8
  br i1 %cond, label %loop, label %exit

exit:
  ret void
}

define void @empty_helper(ptr %p) {
exit:
  ret void
}

define void @test_inline_empty_helper() {
; CHECK-LABEL: Found Allocation in Fn 'test_inline_empty_helper'
; CHECK: Committed inline trial in test_inline_empty_helper
entry:
  %p = tail call dereferenceable_or_null(2048) ptr @malloc(i64 2048)
  call void @empty_helper(ptr %p)
  br label %loop

loop:
  %iv = phi i64 [ 0, %entry ], [ %iv.next, %loop ]
  %addr1 = getelementptr inbounds i64, ptr %p, i64 %iv
  %val1 = load i8, ptr %addr1, align 8
  %iv.add = add i64 %iv, 1
  %addr2 = getelementptr inbounds i64, ptr %p, i64 %iv.add
  %val2 = load i8, ptr %addr2, align 8
  %iv.next = add i64 %iv, 2
  %cond = icmp ult i64 %iv.next, 2048
  br i1 %cond, label %loop, label %exit

exit:
  ret void
}


declare noalias noundef ptr @malloc(i64 noundef) allockind("alloc,uninitialized") allocsize(0)
declare void @unsafe_call(ptr)
declare void @printf()
