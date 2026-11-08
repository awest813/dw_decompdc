#!/usr/bin/env python3
"""Ground-truth check for the PC port texture pipeline.

Part 1 of the tool: TIM and BMP loaders.
"""

import argparse
import struct
import zlib


def die(msg):
	raise SystemExit("vram_check: " + msg)


def load_vram_dump(path):
	"""Parse the 16-bit BMP written by the PC backend (full shadow VRAM)."""
	data = open(path, "rb").read()
	data_off = struct.unpack_from("<I", data, 10)[0]
	w, h = struct.unpack_from("<ii", data, 18)
	planes, bpp = struct.unpack_from("<HH", data, 26)
	rows = []
	if bpp == 16:
		stride = ((w * 2 + 3) // 4) * 4
		fmt = "<%dH" % w
		size = 2
	elif bpp == 32:
		stride = w * 4
		fmt = "<%dI" % w
		size = 4
	else:
		die("unsupported BMP bpp %d" % bpp)
	if h > 0:
		order = range(h - 1, -1, -1)
	else:
		order = range(0, -h)
	for i in order:
		a = data_off + i * stride
		row = struct.unpack_from(fmt, data, a)
		out = []
		for w0 in row:
			if bpp == 32:
				# BMP stores BGRA; fold to the 15-bit VRAM value.
				b0 = w0 & 255
				g0 = (w0 >> 8) & 255
				r0 = (w0 >> 16) & 255
				out.append((r0 >> 3) | ((g0 >> 3) << 5) |
					   ((b0 >> 3) << 10))
			else:
				out.append(w0)
		rows.append(out)
	return w, abs(h), rows


def parse_tim(path):
	"""TIM with this game's byte-length block headers."""
	data = open(path, "rb").read()
	idw, mode = struct.unpack_from("<II", data, 0)
	if idw != 0x10:
		die("not a TIM: id 0x%x" % idw)
	off = 8
	clut = None
	clut_rect = None
	if mode & 8:
		blen = struct.unpack_from("<I", data, off)[0]
		clut_rect = struct.unpack_from("<4h", data, off + 4)
		n = (blen - 12) // 2
		clut = list(struct.unpack_from("<%dH" % n, data, off + 12))
		off += (blen + 3) & ~3
	blen = struct.unpack_from("<I", data, off)[0]
	px_rect = struct.unpack_from("<4h", data, rect_off := off + 4)
	data_words = (blen - 12) // 4
	pix = list(struct.unpack_from("<%dI" % data_words, data, off + 12))
	return {
		"mode": mode,
		"clut": clut,
		"clut_rect": clut_rect,
		"px_rect": px_rect,
		"pix": pix,
	}


def decode_tim_image(tim):
	"""Decode the pixel block to (w_px, h_px, bytes) with 8/4/16bpp rules."""
	mode = tim["mode"] & 7
	rect = tim["px_rect"]
	w_halfwords, h = rect[2], rect[3]
	bytestream = b"".join(struct.pack("<I", w) for w in tim["pix"])
	if mode == 0:
		# 4bpp: 4 pixels per byte, LOW nibble first.
		row_bytes = w_halfwords * 4
		w_px = row_bytes
	elif mode == 1:
		# 8bpp: 2 pixels per byte... no: 1 pixel per byte, 2 per word-half.
		row_bytes = w_halfwords * 2
		w_px = row_bytes
	elif mode == 2:
		w_px = w_halfwords
		row_bytes = w_halfwords * 2
	else:
		die("unknown TIM mode %d" % (tim["mode"] & 7))
	rows = []
	for y in range(h):
		row = bytestream[y * row_bytes:(y + 1) * row_bytes]
		rows.append(row)
	return w_px, h, rows


def write_png(path, w, h, rows_rgb):
	raw = b""
	for y in range(h):
		line = bytearray()
		row = rows_rgb[y]
		for x in range(w):
			line += bytes(row[x])
		raw += b"\x00" + bytes(line)

	def chunk(t, d):
		import zlib
		c = struct.pack(">I", len(d)) + t + d
		return c + struct.pack(">I", zlib.crc32(t + d) & 0xFFFFFFFF)

	header = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
	open(path, "wb").write(
		b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header) +
		chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b""))


def main():
	ap = argparse.ArgumentParser()
	ap.add_argument("tim")
	ap.add_argument("dump")
	ap.add_argument("--outdir", default="build")
	args = ap.parse_args()

	tim = parse_tim(args.tim)
	w_px, h_px, pix_rows = decode_tim_image(tim)
	print("TIM: mode=%d rect=%s clut_rect=%s -> %dx%d px, %d clut entries"
	      % (tim["mode"], tim["px_rect"], tim["clut_rect"], w_px, h_px,
		 len(tim["clut"] or ())))

	w, h, vram = load_vram_dump(args.dump)
	print("dump: %dx%d" % (w, h))
	return 0


if __name__ == "__main__":
	main()


def expected_screen(tim, w_px, h_px, pix_rows):
	"""Reference-render the landing FT4: CLUT[idx], 1:1 UV mapping."""
	clut = tim["clut"]
	rows = []
	for v in range(240):
		byte_row = pix_rows[v]
		row = []
		for u in range(256):
			idx = byte_row[u]
			if idx == 0:
				row.append(0)
			else:
				row.append(clut[idx] & 0x7FFF)
		rows.append(row)
	return rows


def main():
	ap = argparse.ArgumentParser()
	ap.add_argument("tim")
	ap.add_argument("dump")
	ap.add_argument("--outdir", default="build")
	args = ap.parse_args()

	tim = parse_tim(args.tim)
	w_px, h_px, pix_rows = decode_tim_image(tim)
	print("TIM: mode=%d rect=%s clut_rect=%s -> %dx%d px"
	      % (tim["mode"], tim["px_rect"], tim["clut_rect"], w_px, h_px))

	w, h, vram = load_vram_dump(args.dump)
	print("dump: %dx%d" % (w, h))

	# 1. Verify the CLUT upload at (0,480).
	clut_x, clut_y = tim["clut_rect"][0], tim["clut_rect"][1]
	bad = 0
	for i, c in enumerate(tim["clut"]):
		got = vram[clut_y][clut_x + i]
		if got != c:
			bad += 1
			if bad <= 4:
				print("  CLUT[%d]: file %04x vs vram %04x"
				      % (i, c, got))
	print("CLUT upload: %d/%d entries differ"
	      % (bad, len(tim["clut"])))

	# 2. Verify the pixel upload at (768,0), 160 halfwords per row.
	px, py, pw, ph = tim["px_rect"]
	bytestream = b"".join(struct.pack("<I", w) for w in tim["pix"])
	bad = 0
	total = 0
	for y in range(ph):
		want = bytestream[y * (pw * 2):(y + 1) * pw * 2]
		row = vram[py + y]
		for xh in range(pw):
			word = row[px + xh]
			hi = (word >> 8) & 255
			lo = word & 255
			got = bytes((lo, hi))
			want2 = want[xh * 2:xh * 2 + 2]
			total += 2
			if got != want2:
				bad += 2
				if bad <= 4:
					print("  pix(%d,%d): file %s vs vram %s"
					      % (xh, y, want2.hex(), got.hex()))
	print("pixel upload: %d/%d bytes differ" % (bad, total))

	# 3. Compare the reference screen against both buffers.
	exp = expected_screen(tim, w_px, h_px, pix_rows)
	for buf in (0, 1):
		base = buf * 240
		bad = 0
		total = 0
		for y in range(240):
			got_row = vram[base + y]
			exp_row = exp[y]
			for x in 0, 64, 128, 192, 255:
				total += 1
				if got_row[x] != exp_row[x]:
					bad += 5 * 0 + 1
		print("buffer %d sample: %d/%d sample points differ"
		      % (buf, bad, total))


if __name__ == "__main__":
	main()
