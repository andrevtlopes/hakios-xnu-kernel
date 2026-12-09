"""arch/arm64/boot/mkidentity.py on devices that are not iPhones: the Vision Pro's device tree has a 3648-high
artwork-device-subtype (two panels, not a screen) and no /product/haptics.

    python3 workbench/mkidentity_test.py
"""
import importlib.util
import struct
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('mkidentity', ROOT / 'arch/arm64/boot/mkidentity.py')
mk = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mk)


def u32(n):
    return struct.pack('<I', n)


def node(props, children=()):
    out = struct.pack('<II', len(props), len(children))
    for name, value in props:
        out += name.encode().ljust(32, b'\0') + u32(len(value)) + value + b'\0' * (-len(value) % 4)
    for child in children:
        out += child
    return out


def tree(product_props, product_children=()):
    arm_io = node([('name', b'arm-io\0'), ('compatible', b'arm-io,t8110\0')])
    product = node([('name', b'product\0')] + product_props, product_children)
    return node([('name', b'device-tree\0'), ('model', b'RealityDevice14,1\0')], [arm_io, product])


VISION = [('artwork-device-subtype', u32(3648)), ('artwork-scale-factor', u32(2)),
          ('screen-capture-width', u32(1920)), ('screen-capture-height', u32(1080)), ('product-name', b'Apple Vision Pro\0')]


class VisionPro(unittest.TestCase):
    def test_a_device_with_no_haptics_has_an_empty_section(self):
        platform, size, sections = mk.identity(tree(VISION))
        self.assertEqual(platform, 't8110')
        sections = dict(sections)
        self.assertEqual(sections['identity_haptics'], [])
        self.assertEqual(sections['identity_camera'], [])
        self.assertIn(('product-name', b'Apple Vision Pro\0'), sections['identity_product'])

    def test_a_screen_that_is_not_an_iphones_takes_the_capture_size(self):
        self.assertEqual(mk.identity(tree(VISION))[1], (1920, 1080, 2))

    def test_the_screen_can_be_given(self):
        self.assertEqual(mk.identity(tree(VISION), (3660, 3200, 2))[1], (3660, 3200, 2))

    def test_an_iphone_keeps_its_table(self):
        props = [('artwork-device-subtype', u32(2436)), ('artwork-scale-factor', u32(3))]
        self.assertEqual(mk.identity(tree(props))[1], (1125, 2436, 3))

    def test_an_unknown_height_with_no_capture_size_is_refused(self):
        props = [('artwork-device-subtype', u32(9999)), ('artwork-scale-factor', u32(2))]
        with self.assertRaises(SystemExit):
            mk.identity(tree(props))

    def test_the_blob_carries_the_empty_sections(self):
        blob = mk.blob(*mk.identity(tree(VISION)))
        self.assertEqual(blob[:4], b'IDNT')


if __name__ == '__main__':
    unittest.main()
