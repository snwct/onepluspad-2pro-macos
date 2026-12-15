#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host tests for SM8750 CPU cluster/core topology and clock frequencies in ADT."""
from pathlib import Path
import re
import runpy
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
DTSI = REPO / 'boot/adt/dts/sm8750.dtsi'
BOARD_DTS = REPO / 'boards/erhai/erhai.dts'


def build_fdt(root_props, children):
    """Build a minimal valid v17 flattened device tree blob."""
    strings = bytearray()
    string_offsets = {}

    def intern(name):
        if name not in string_offsets:
            string_offsets[name] = len(strings)
            strings.extend(name.encode() + b'\0')
        return string_offsets[name]

    struct_block = bytearray()

    def emit_node(name, props, kids):
        struct_block.extend(struct.pack('>I', 1))  # FDT_BEGIN_NODE
        raw_name = name.encode() + b'\0'
        struct_block.extend(raw_name + bytes(-len(raw_name) % 4))
        for key, value in props:
            struct_block.extend(struct.pack('>III', 3, len(value), intern(key)))  # FDT_PROP
            struct_block.extend(value + bytes(-len(value) % 4))
        for child_name, child_props, child_kids in kids:
            emit_node(child_name, child_props, child_kids)
        struct_block.extend(struct.pack('>I', 2))  # FDT_END_NODE

    emit_node('', root_props, children)
    struct_block.extend(struct.pack('>I', 9))  # FDT_END

    header_size = 40
    rsvmap = struct.pack('>QQ', 0, 0)
    off_mem_rsvmap = header_size
    off_dt_struct = off_mem_rsvmap + len(rsvmap)
    off_dt_strings = off_dt_struct + len(struct_block)
    totalsize = off_dt_strings + len(strings)
    header = struct.pack(
        '>10I',
        0xd00dfeed,
        totalsize,
        off_dt_struct,
        off_dt_strings,
        off_mem_rsvmap,
        17,
        16,
        0,
        len(strings),
        len(struct_block),
    )
    return bytes(header + rsvmap + struct_block + strings)


def parse_adt(blob, offset=0):
    """Parse an Apple Device Tree binary node into (props_dict, children_dict, next_offset)."""
    nprops, nchildren = struct.unpack_from('<II', blob, offset)
    cursor = offset + 8
    props = {}
    for _ in range(nprops):
        raw_name, length = struct.unpack_from('<32sI', blob, cursor)
        cursor += 36
        key = raw_name.split(b'\0', 1)[0].decode()
        props[key] = blob[cursor:cursor + length]
        cursor += (length + 3) & ~3
    children = {}
    for _ in range(nchildren):
        cprops, ckids, cursor = parse_adt(blob, cursor)
        cname = cprops['name'].rstrip(b'\0').decode()
        children[cname] = (cprops, ckids)
    return props, children, cursor


def parse_sm8750_cpu_defs():
    """Extract CPU node definitions from sm8750.dtsi and cluster-type overrides from erhai.dts."""
    dtsi_text = DTSI.read_text()
    board_text = BOARD_DTS.read_text()

    cpus_match = re.search(r'cpus\s*\{(.*?)\n\t\};', dtsi_text, re.S)
    assert cpus_match is not None
    cpus_body = cpus_match.group(1)

    def u32_prop(text, key):
        m = re.search(rf'{re.escape(key)}\s*=\s*<([^>]+)>;', text)
        assert m is not None, f'missing {key}'
        return [int(tok, 0) for tok in m.group(1).split()]

    assert 'bus-frequency' not in cpus_body, 'sm8750.dtsi must not invent a bus-frequency below 24 MHz'
    timebase = u32_prop(cpus_body, 'timebase-frequency')

    cluster_types = dict(re.findall(r'&(cpu\d+)\s*\{\s*unixnu,cluster-type\s*=\s*"([EP])";\s*\};', board_text))
    cpu_blocks = re.findall(r'(cpu\d+):\s*(cpu@[0-9a-fA-F]+)\s*\{([^}]*)\};', cpus_body, re.S)
    cpus = []
    for label, unit, body in cpu_blocks:
        cpus.append({
            'label': label,
            'unit': unit,
            'reg': u32_prop(body, 'reg'),
            'clock-frequency': u32_prop(body, 'clock-frequency'),
            'unixnu,die-cluster-id': u32_prop(body, 'unixnu,die-cluster-id'),
            'unixnu,cluster-core-id': u32_prop(body, 'unixnu,cluster-core-id'),
            'unixnu,l2-cache-id': u32_prop(body, 'unixnu,l2-cache-id'),
            'unixnu,l2-cache-size': u32_prop(body, 'unixnu,l2-cache-size'),
            'unixnu,cluster-type': cluster_types[label],
        })
    return timebase, cpus


def pack_cells(values):
    return struct.pack(f'>{len(values)}I', *values)


class AdtCpuTopologyTest(unittest.TestCase):
    def _load_staged_devicetree(self, tmp):
        boot_kc = runpy.run_path(str(REPO / 'tools/boot-build-kc.py'))
        boot_kc['stage_adt_sources'](tmp)
        scripts_dir = str(tmp / 'UniXNU/scripts')
        sys.path.insert(0, scripts_dir)
        try:
            for mod_name in list(sys.modules):
                if mod_name == 'unixnu' or mod_name.startswith('unixnu.'):
                    del sys.modules[mod_name]
            import unixnu.devicetree as dt
            self.assertEqual(Path(dt.__file__).resolve(), (tmp / 'UniXNU/scripts/unixnu/devicetree.py').resolve())
            return dt
        finally:
            sys.path.remove(scripts_dir)

    def _assert_sm8750_adt_cpus(self, adt):
        _, root_children, end = parse_adt(adt)
        self.assertEqual(end, len(adt))
        _, cpu_nodes = root_children['cpus']
        self.assertEqual(len(cpu_nodes), 8)

        for idx in range(8):
            cprops, _ = cpu_nodes[f'cpu{idx}']
            is_prime = idx >= 6
            expected_cluster = 1 if is_prime else 0
            expected_core = idx - 6 if is_prime else idx
            expected_clock = 4320000000 if is_prime else 3532800000
            expected_type = ord('P') if is_prime else ord('E')

            self.assertEqual(cprops['state'], b'running\0' if idx == 0 else b'waiting\0')
            self.assertEqual(struct.unpack('<I', cprops['cluster-type'])[0], expected_type)
            self.assertEqual(struct.unpack('<I', cprops['die-cluster-id'])[0], expected_cluster)
            self.assertEqual(struct.unpack('<I', cprops['cluster-core-id'])[0], expected_core)
            self.assertEqual(struct.unpack('<I', cprops['l2-cache-id'])[0], expected_cluster)
            self.assertEqual(struct.unpack('<I', cprops['l2-cache-size'])[0], 12 * 1024 * 1024)
            self.assertEqual(struct.unpack('<I', cprops['timebase-frequency'])[0], 19200000)
            # clock-frequency must be 8-byte u64 (4.32 GHz > UINT32_MAX).
            self.assertEqual(len(cprops['clock-frequency']), 8)
            self.assertEqual(struct.unpack('<Q', cprops['clock-frequency'])[0], expected_clock)
            # bus-frequency must not be emitted below 24 MHz (leave pe_identify_machine.c fallback intact).
            self.assertNotIn('bus-frequency', cprops)

    def test_sm8750_adt_cpu_topology_and_frequencies(self):
        timebase, cpus = parse_sm8750_cpu_defs()
        self.assertEqual(len(cpus), 8)
        self.assertEqual(timebase, [19200000])

        cpu_fdt_children = []
        for cpu in cpus:
            props = [
                ('device_type', b'cpu\0'),
                ('compatible', b'qcom,oryon\0'),
                ('reg', pack_cells(cpu['reg'])),
                ('clock-frequency', pack_cells(cpu['clock-frequency'])),
                ('unixnu,cluster-type', cpu['unixnu,cluster-type'].encode() + b'\0'),
                ('unixnu,die-cluster-id', pack_cells(cpu['unixnu,die-cluster-id'])),
                ('unixnu,cluster-core-id', pack_cells(cpu['unixnu,cluster-core-id'])),
                ('unixnu,l2-cache-id', pack_cells(cpu['unixnu,l2-cache-id'])),
                ('unixnu,l2-cache-size', pack_cells(cpu['unixnu,l2-cache-size'])),
            ]
            cpu_fdt_children.append((cpu['unit'], props, []))

        fdt = build_fdt(
            [
                ('model', b'OnePlus Pad 2 Pro\0'),
                ('compatible', b'oneplus,erhai\0qcom,sm8750\0'),
                ('#address-cells', pack_cells([2])),
                ('#size-cells', pack_cells([2])),
            ],
            [
                ('memory@0', [('device_type', b'memory\0'), ('reg', pack_cells([0, 0x80000000, 1, 0]))], []),
                (
                    'cpus',
                    [
                        ('#address-cells', pack_cells([2])),
                        ('#size-cells', pack_cells([0])),
                        ('timebase-frequency', pack_cells(timebase)),
                    ],
                    cpu_fdt_children,
                ),
                ('psci', [('compatible', b'arm,psci-1.0\0'), ('method', b'smc\0')], []),
            ],
        )

        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            dt = self._load_staged_devicetree(tmp)
            dtb_path = tmp / 'erhai.dtb'
            dtb_path.write_bytes(fdt)
            adt = dt.generate(dtb_path, {})

            self._assert_sm8750_adt_cpus(adt)

            # When dtc is installed, also compile the real board DTS + sm8750.dtsi end-to-end.
            dtc = shutil.which('dtc')
            if dtc is not None:
                staged_dts = tmp / 'erhai.dts'
                staged_dts.write_text(
                    BOARD_DTS.read_text().replace('/* XNU_RAM_REG */', 'reg = <0x0 0x80000000 0x1 0x0>;')
                )
                compiled_dtb = tmp / 'erhai-dtc.dtb'
                subprocess.run(
                    [dtc, '-I', 'dts', '-O', 'dtb', '-i', str(DTSI.parent), '-o', str(compiled_dtb), str(staged_dts)],
                    check=True,
                )
                self._assert_sm8750_adt_cpus(dt.generate(compiled_dtb, {}))

    def test_optional_properties_omitted_and_invalid_cells_rejected(self):
        minimal_fdt = build_fdt(
            [
                ('model', b'Minimal\0'),
                ('compatible', b'test,minimal\0'),
                ('#address-cells', pack_cells([2])),
                ('#size-cells', pack_cells([2])),
            ],
            [
                ('memory@0', [('device_type', b'memory\0'), ('reg', pack_cells([0, 0x80000000, 0, 0x10000000]))], []),
                (
                    'cpus',
                    [('#address-cells', pack_cells([2])), ('#size-cells', pack_cells([0])), ('timebase-frequency', pack_cells([24000000]))],
                    [('cpu@0', [('device_type', b'cpu\0'), ('compatible', b'arm,armv8\0'), ('reg', pack_cells([0, 0]))], [])],
                ),
            ],
        )
        bad_freq_fdt = build_fdt(
            [
                ('model', b'Bad\0'),
                ('compatible', b'test,bad\0'),
                ('#address-cells', pack_cells([2])),
                ('#size-cells', pack_cells([2])),
            ],
            [
                ('memory@0', [('device_type', b'memory\0'), ('reg', pack_cells([0, 0x80000000, 0, 0x10000000]))], []),
                (
                    'cpus',
                    [('#address-cells', pack_cells([2])), ('#size-cells', pack_cells([0])), ('timebase-frequency', pack_cells([24000000]))],
                    [('cpu@0', [('device_type', b'cpu\0'), ('compatible', b'arm,armv8\0'), ('reg', pack_cells([0, 0])),
                                ('clock-frequency', pack_cells([1, 2, 3]))], [])],
                ),
            ],
        )
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            dt = self._load_staged_devicetree(tmp)
            min_dtb = tmp / 'min.dtb'
            min_dtb.write_bytes(minimal_fdt)
            adt = dt.generate(min_dtb, {})
            _, root_children, _ = parse_adt(adt)
            cprops, _ = root_children['cpus'][1]['cpu0']
            for absent in ('die-cluster-id', 'cluster-core-id', 'l2-cache-id', 'l2-cache-size', 'clock-frequency', 'bus-frequency'):
                self.assertNotIn(absent, cprops)

            bad_dtb = tmp / 'bad.dtb'
            bad_dtb.write_bytes(bad_freq_fdt)
            with self.assertRaises(dt.Error):
                dt.generate(bad_dtb, {})


if __name__ == '__main__':
    unittest.main()
