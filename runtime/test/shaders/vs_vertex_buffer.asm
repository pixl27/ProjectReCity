; d3d12_vertex_buffer: the VS fetch call loads POSITION0.xy into v4/v5.
; The R32G32_FLOAT input supplies the format defaults z=0 and w=1.
	s_swappc_b64 s[0:1], s[2:3]
	exp pos0 v4, v5, v6, v7 done
	s_endpgm
