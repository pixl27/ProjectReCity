; TEXCOORD0 is input register 0 here; POSITION0 is input register 1.
	s_swappc_b64 s[0:1], s[2:3]
	exp pos0 v8, v9, v10, v11 done
	exp param0 v4, v5, v6, v7
	s_endpgm
