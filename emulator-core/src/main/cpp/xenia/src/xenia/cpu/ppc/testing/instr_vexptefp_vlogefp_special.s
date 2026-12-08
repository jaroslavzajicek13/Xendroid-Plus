# vexptefp/vlogefp special inputs and non-integer results (shared VMX A64
# leaf helpers: results are the correctly rounded exp2/log2; FZ flushes a
# denormal result to zero, and a NaN comes out quiet).

test_vlogefp_special_1:
  #_ REGISTER_IN v4 [BF800000, 00000000, 7F800000, 7F800001]
  vlogefp v5, v4
  blr
  #_ REGISTER_OUT v5 [7FC00000, FF800000, 7F800000, 7FC00001]

test_vlogefp_special_2:
  #_ REGISTER_IN v4 [80000000, 00000001, FF800000, 3FC00000]
  vlogefp v5, v4
  blr
  #_ REGISTER_OUT v5 [FF800000, FF800000, 7FC00000, 3F15C01A]

test_vlogefp_special_in_place:
  #_ REGISTER_IN v4 [3FC00000, 41000000, 00800000, 7F7FFFFF]
  vlogefp v4, v4
  blr
  #_ REGISTER_OUT v4 [3F15C01A, 40400000, C2FC0000, 43000000]

test_vexptefp_special_1:
  #_ REGISTER_IN v3 [3FC00000, BF000000, C3160000, 43000000]
  vexptefp v4, v3
  blr
  #_ REGISTER_OUT v4 [403504F3, 3F3504F3, 00000000, 7F800000]

test_vexptefp_special_2:
  #_ REGISTER_IN v3 [FF800000, 7F800000, 7F800001, C2FD0000]
  vexptefp v4, v3
  blr
  #_ REGISTER_OUT v4 [00000000, 7F800000, 7FC00001, 00000000]

test_vexptefp_special_in_place:
  #_ REGISTER_IN v3 [00000001, 80000000, C2FC0000, 42FE0000]
  vexptefp v3, v3
  blr
  #_ REGISTER_OUT v3 [3F800000, 3F800000, 00800000, 7F000000]
