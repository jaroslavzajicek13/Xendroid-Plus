# The VMX FPCR mode (FZ, round to nearest) must not reach a scalar compare in
# a block entered by a branch from vector code (edge fc0ed6e81). A denormal
# compared against zero is greater; with FZ it would read as equal.

test_fpcr_vmx_edge_branch:
  #_ REGISTER_IN f1 0x0000000000000001
  #_ REGISTER_IN f2 0x0000000000000000
  #_ REGISTER_IN r4 0
  vaddfp v3, v1, v2
  cmpwi r4, 0
  beq 1f
  vaddfp v4, v1, v2
1:
  fcmpu cr1, f1, f2
  mfcr r5
  rlwinm r5, r5, 0, 4, 7
  blr
  #_ REGISTER_OUT r5 0x04000000

test_fpcr_vmx_edge_fallthrough:
  #_ REGISTER_IN f1 0x0000000000000001
  #_ REGISTER_IN f2 0x0000000000000000
  #_ REGISTER_IN r4 1
  vaddfp v3, v1, v2
  cmpwi r4, 0
  beq 1f
  vaddfp v4, v1, v2
1:
  fcmpu cr1, f1, f2
  mfcr r5
  rlwinm r5, r5, 0, 4, 7
  blr
  #_ REGISTER_OUT r5 0x04000000

test_fpcr_vmx_edge_same_block:
  #_ REGISTER_IN f1 0x0000000000000001
  #_ REGISTER_IN f2 0x0000000000000000
  vaddfp v3, v1, v2
  fcmpu cr1, f1, f2
  mfcr r5
  rlwinm r5, r5, 0, 4, 7
  blr
  #_ REGISTER_OUT r5 0x04000000

test_fpcr_vmx_edge_loop:
  #_ REGISTER_IN f1 0x0000000000000001
  #_ REGISTER_IN f2 0x0000000000000000
  #_ REGISTER_IN r4 3
  li r6, 0
1:
  fcmpu cr1, f1, f2
  mfcr r5
  rlwinm r5, r5, 0, 4, 7
  or r6, r6, r5
  vaddfp v3, v1, v2
  addic. r4, r4, -1
  bne 1b
  blr
  #_ REGISTER_OUT r6 0x04000000

test_fpcr_vmx_edge_fadd_after_branch:
  #_ REGISTER_IN f1 0x0000000000000001
  #_ REGISTER_IN f2 0x0000000000000000
  #_ REGISTER_IN r4 0
  vaddfp v3, v1, v2
  cmpwi r4, 0
  beq 1f
  vaddfp v4, v1, v2
1:
  fadd f3, f1, f2
  blr
  #_ REGISTER_OUT f3 0x0000000000000001

test_fpcr_vmx_edge_lfs_denormal:
  #_ REGISTER_IN r4 0x00000001
  vaddfp v3, v1, v2
  stw r4, -16(r1)
  lfs f3, -16(r1)
  vaddfp v4, v1, v2
  blr
  #_ REGISTER_OUT f3 0x36A0000000000000

test_fpcr_vmx_edge_frsp_denormal:
  #_ REGISTER_IN f1 0x36A0000000000000
  vaddfp v3, v1, v2
  frsp f3, f1
  vaddfp v4, v1, v2
  blr
  #_ REGISTER_OUT f3 0x36A0000000000000

test_fpcr_vmx_edge_stfs_denormal:
  #_ REGISTER_IN f1 0x36A0000000000000
  vaddfp v3, v1, v2
  stfs f1, -16(r1)
  vaddfp v4, v1, v2
  lwz r5, -16(r1)
  blr
  #_ REGISTER_OUT r5 0x00000001
