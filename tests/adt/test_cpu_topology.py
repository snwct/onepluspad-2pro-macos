#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host tests for ADT CPU topology and clock-frequency generation rules."""
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / 'boot/adt'))
from unixnu import devicetree as dt  # noqa: E402


def pack_cells(*values):
    return struct.pack(f'>{len(values)}I', *values)


def build_fdt(cpu_children):
    """Build a minimal v17 FDT containing /memory, /cpus, and /psci."""
    strings, offsets, body = bytearray(), {}, bytearray()

    def intern(name):
        if name not in offsets:
            offsets[name] = len(strings)
            strings.extend(name.encode() + b'\0')
        return offsets[name]

    def emit(name, props, kids):
        body.extend(struct.pack('>I', 1))
        raw = name.encode() + b'\0'
        body.extend(raw + bytes(-len(raw) % 4))
        for key, value in props:
            body.extend(struct.pack('>III', 3, len(value), intern(key)))
            body.extend(value + bytes(-len(value) % 4))
        for cname, cprops, ckids in kids:
            emit(cname, cprops, ckids)
        body.extend(struct.pack('>I', 2))

    emit(
        '',
        [
            ('model', b'OnePlus Pad 2 Pro\0'),
            ('compatible', b'oneplus,erhai\0qcom,sm8750\0'),
            ('#address-cells', pack_cells(2)),
            ('#size-cells', pack_cells(2)),
        ],
        [
            ('memory@0', [('device_type', b'memory\0'), ('reg', pack_cells(0, 0x80000000, 1, 0))], []),
            ('cpus', [('#address-cells', pack_cells(2)), ('#size-cells', pack_cells(0)),
                      ('timebase-frequency', pack_cells(19200000))], cpu_children),
            ('psci', [('compatible', b'arm,psci-1.0\0'), ('method', b'smc\0')], []),
        ],
    )
    body.extend(struct.pack('>I', 9))
    rsvmap = struct.pack('>QQ', 0, 0)
    off_struct = 40 + len(rsvmap)
    off_strings = off_struct + len(body)
    header = struct.pack('>10I', 0xd00dfeed, off_strings + len(strings), off_struct, off_strings, 40,
                         17, 16, 0, len(strings), len(body))
    return bytes(header + rsvmap + body + strings)


def parse_adt(blob, offset=0):
    nprops, nchildren = struct.unpack_from('<II', blob, offset)
    cursor = offset + 8
    props = {}
    for _ in range(nprops):
        raw_name, length = struct.unpack_from('<32sI', blob, cursor)
        cursor += 36
        props[raw_name.split(b'\0', 1)[0].decode()] = blob[cursor:cursor + length]
        cursor += (length + 3) & ~3
    children = {}
    for _ in range(nchildren):
        cprops, ckids, cursor = parse_adt(blob, cursor)
        children[cprops['name'].rstrip(b'\0').decode()] = (cprops, ckids)
    return props, children, cursor


class AdtCpuTopologyTest(unittest.TestCase):
    def _assert_6_plus_2(self, adt):
        _, root_children, end = parse_adt(adt)
        self.assertEqual(end, len(adt))
        _, cpus = root_children['cpus']
        self.assertEqual(len(cpus), 8)
        for idx in range(8):
            cprops, _ = cpus[f'cpu{idx}']
            prime = idx >= 6
            self.assertEqual(cprops['state'], b'running\0' if idx == 0 else b'waiting\0')
            self.assertEqual(struct.unpack('<I', cprops['cluster-type'])[0], ord('P' if prime else 'E'))
            self.assertEqual(struct.unpack('<I', cprops['die-cluster-id'])[0], 1 if prime else 0)
            self.assertEqual(struct.unpack('<I', cprops['cluster-core-id'])[0], idx - 6 if prime else idx)
            self.assertEqual(struct.unpack('<I', cprops['l2-cache-id'])[0], 1 if prime else 0)
            self.assertEqual(struct.unpack('<I', cprops['l2-cache-size'])[0], 12 * 1024 * 1024)
            self.assertEqual(struct.unpack('<I', cprops['timebase-frequency'])[0], 19200000)
            self.assertEqual(len(cprops['clock-frequency']), 8)
            self.assertEqual(struct.unpack('<Q', cprops['clock-frequency'])[0],
                             4320000000 if prime else 3532800000)
            self.assertNotIn('bus-frequency', cprops)

    def test_topology_and_u64_clock_generation(self):
        nodes = []
        for idx in range(8):
            prime = idx >= 6
            mpidr = (0x10000 + (idx - 6) * 0x100) if prime else idx * 0x100
            clk = pack_cells(0x1, 0x017df800) if prime else pack_cells(0x0, 0xd2924000)
            nodes.append((
                f'cpu@{mpidr:x}',
                [
                    ('device_type', b'cpu\0'),
                    ('compatible', b'qcom,oryon\0'),
                    ('reg', pack_cells(0, mpidr)),
                    ('clock-frequency', clk),
                    ('unixnu,cluster-type', (b'P\0' if prime else b'E\0')),
                    ('unixnu,die-cluster-id', pack_cells(1 if prime else 0)),
                    ('unixnu,cluster-core-id', pack_cells(idx - 6 if prime else idx)),
                    ('unixnu,l2-cache-id', pack_cells(1 if prime else 0)),
                    ('unixnu,l2-cache-size', pack_cells(12 * 1024 * 1024)),
                ],
                [],
            ))
        with tempfile.TemporaryDirectory() as td:
            dtb = Path(td) / 'synthetic.dtb'
            dtb.write_bytes(build_fdt(nodes))
            self._assert_6_plus_2(dt.generate(dtb, {}))

            if shutil.which('dtc'):
                dts = Path(td) / 'erhai.dts'
                dts.write_text((REPO / 'boards/erhai/erhai.dts').read_text().replace(
                    '/* XNU_RAM_REG */', 'reg = <0x0 0x80000000 0x1 0x0>;'))
                real_dtb = Path(td) / 'erhai.dtb'
                subprocess.run(['dtc', '-q', '-I', 'dts', '-O', 'dtb',
                                '-i', str(REPO / 'boot/adt/dts'), '-o', str(real_dtb), str(dts)], check=True)
                self._assert_6_plus_2(dt.generate(real_dtb, {}))

    def test_optional_omission_u32_clock_and_bad_cell_width(self):
        cases = [
            ('cpu@0', [('device_type', b'cpu\0'), ('compatible', b'arm,armv8\0'), ('reg', pack_cells(0, 0))], []),
            ('cpu@100', [('device_type', b'cpu\0'), ('compatible', b'arm,armv8\0'), ('reg', pack_cells(0, 0x100)),
                         ('clock-frequency', pack_cells(2400000000))], []),
        ]
        bad = [('cpu@0', [('device_type', b'cpu\0'), ('compatible', b'arm,armv8\0'), ('reg', pack_cells(0, 0)),
                          ('clock-frequency', pack_cells(1, 2, 3))], [])]
        with tempfile.TemporaryDirectory() as td:
            dtb = Path(td) / 'opt.dtb'
            dtb.write_bytes(build_fdt(cases))
            _, children, _ = parse_adt(dt.generate(dtb, {}))
            c0 = children['cpus'][1]['cpu0'][0]
            for absent in ('die-cluster-id', 'cluster-core-id', 'l2-cache-id', 'l2-cache-size',
                           'clock-frequency', 'bus-frequency'):
                self.assertNotIn(absent, c0)
            c1 = children['cpus'][1]['cpu1'][0]
            self.assertEqual(struct.unpack('<Q', c1['clock-frequency'])[0], 2400000000)

            bad_dtb = Path(td) / 'bad.dtb'
            bad_dtb.write_bytes(build_fdt(bad))
            with self.assertRaises(dt.Error):
                dt.generate(bad_dtb, {})


if __name__ == '__main__':
    unittest.main()
