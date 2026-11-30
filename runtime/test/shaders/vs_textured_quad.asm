; d3d12_textured_quad: fetch POSITION0 (R32G32_FLOAT) and use its XY as UV.
; Clip-space corners at +/-1 cover the viewport and sample two texture periods.
	s_swappc_b64 s[0:1], s[2:3]
	exp pos0 v4, v5, v6, v7 done
	exp param0 v4, v5, v6, v7
	s_endpgm
