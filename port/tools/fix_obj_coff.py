#!/usr/bin/env python3
"""Post-process a COFF game object for the port build (Windows toolchain).

COFF counterpart of fix_obj.py, which relies on objcopy features that
LLVM does not implement for COFF ("--set-section-alignment" and
"--rename-section"). This script parses the object file directly:

1. Raises the alignment of every data section to at least 4 bytes, as
   the original build does (see fix_obj.py).

2. For overlay objects (--overlay NAME), renames .data/.bss to
   dw_ovl_NAME_data / dw_ovl_NAME_bss so the linker groups each
   overlay's data; the port runtime uses the __start_/__stop_ bounds to
   restore the data on overlay reload.

Renaming is safe: COFF relocations and symbols reference sections by
number, not by name. Names longer than 8 bytes live in the string table
behind a "/offset" section name, so renames append there and update the
table size.
"""

import argparse
import re
import struct
import sys

MIN_ALIGN = 4

DATA_RE = re.compile(r'^\.(data|bss|rodata|rdata)(\..+)?$')
MERGEABLE_RE = re.compile(r'^\.(rodata|rdata)\.(str|cst)|\$')

IMAGE_SCN_ALIGN_1BYTES = 0x00100000


def align_chars(n):
	"""Characteristics bits for 2^n byte alignment (COFF: 1..8192)."""
	return ((n.bit_length() - 1) << 20) & 0x00E00000


class Obj:
	def __init__(self, data):
		self.data = bytearray(data)
		(machine, nsections, _, sym_ptr, nsyms, _, _) = \
			struct.unpack_from('<HHIIIHH', self.data, 0)
		self.nsections = nsections
		self.sym_ptr = sym_ptr
		self.nsyms = nsyms
		# The string table follows the symbol table (18 bytes each).
		self.strtab_off = sym_ptr + nsyms * 18
		self.sections = []
		off = 20
		for i in range(nsections):
			fields = struct.unpack_from('<8sIIIIIIHHI', self.data,
						    off)
			self.sections.append({
				'index': i + 1,
				'offset': off,
				'name_raw': fields[0],
				'size': fields[3],
				'chars': fields[9],
			})
			off += 40

	def section_name(self, sec):
		raw = sec['name_raw']
		if raw[0:1] == b'/':
			strtab = self.string_table()
			off = int(raw[1:].rstrip(b'\0'))
			end = strtab.index(b'\0', off)
			return strtab[off:end].decode()
		return raw.rstrip(b'\0').decode('latin-1')

	def string_table(self):
		if self._strtab is None:
			size = struct.unpack_from('<I', self.data,
						  self.strtab_off)[0]
			self._strtab = bytes(
				self.data[self.strtab_off:
					  self.strtab_off + size])
		return self._strtab

	_strtab = None

	def set_name(self, sec, name):
		if len(name) <= 8:
			sec['name_raw'] = name.encode('latin-1').ljust(8, b'\0')
			return
		strtab = bytearray(self.string_table())
		pos = len(strtab)
		strtab += name.encode('latin-1') + b'\0'
		struct.pack_into('<I', strtab, 0, len(strtab))
		self._strtab = bytes(strtab)
		# Rewrite the whole file tail: the string table is the last
		# part of the object.
		self.data = bytearray(self.data[:self.strtab_off]) + strtab
		sec['name_raw'] = ('/%d' % pos).encode('latin-1').ljust(8, b'\0')

	def flush(self):
		for sec in self.sections:
			struct.pack_into('<8s', self.data, sec['offset'],
					 sec['name_raw'])
			struct.pack_into('<I', self.data, sec['offset'] + 36,
					 sec['chars'])
		if self._strtab is not None:
			self.data[self.strtab_off:] = self._strtab


def main():
	p = argparse.ArgumentParser(description=__doc__)
	p.add_argument('--overlay', help='overlay name for data grouping')
	p.add_argument('object')
	args = p.parse_args()

	obj = Obj(open(args.object, 'rb').read())
	changed = False
	for sec in obj.sections:
		name = obj.section_name(sec)
		if not DATA_RE.match(name) or MERGEABLE_RE.match(name):
			continue
		align = 1 << ((sec['chars'] >> 20) & 7)
		if align < MIN_ALIGN:
			sec['chars'] = (sec['chars'] & ~0x00E00000) | \
				align_chars(MIN_ALIGN)
			changed = True
		if args.overlay:
			kind = 'bss' if name.startswith('.bss') else \
				DATA_RE.match(name).group(1)
			if kind in ('data', 'bss'):
				obj.set_name(sec,
					     'dw_ovl_%s_%s' % (args.overlay,
							       kind))
				changed = True

	if changed:
		obj.flush()
		with open(args.object, 'wb') as f:
			f.write(obj.data)
	return 0


if __name__ == '__main__':
	sys.exit(main())
