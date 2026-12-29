#!/usr/bin/env python3
"""A filtered replacement must give its empty texels no weight and keep the unfiltered outline."""

from pathlib import Path


SOURCE = Path(__file__).resolve().parents[1] / "src" / "gpu_gl_renderer.c"
source = SOURCE.read_text(encoding="utf-8")
body = source[source.index('"vec4 hd_texel_filtered('):]
body = body[:body.index('"}\\n"')]

assert "if(n.a==0.0) ++empty; else" in body, "an empty texel must carry no weight"
assert "if(empty==0) return c;" in body, "a picture without holes keeps its filtered sample"
assert "if(own.a==0.0) return vec4(0.0);" in body, "the nearest texel must decide what is seen"
print("test_gl_hd_filter_holes: OK")
