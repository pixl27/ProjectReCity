; s0 and s1 are independent dynamic resource and sampler indices.
; The explicitly tagged host envelope supplies the guest heap bases in s[28:31].
	s_lshl_b32 s4, s0, 5
	s_lshl_b32 s5, s1, 5
	s_load_dwordx8 s[8:15], s[28:29], s4
	s_load_dwordx4 s[16:19], s[30:31], s5
	s_waitcnt lgkmcnt(0)
	v_mov_b32_e32 v2, 0x3fa00000
	v_mov_b32_e32 v3, 0x3e800000
	image_sample v[4:7], v[2:3], s[8:15], s[16:19] dmask:0xf dim:SQ_RSRC_IMG_2D
	s_waitcnt vmcnt(0)
	exp mrt0 v4, v5, v6, v7 done vm
	s_endpgm
