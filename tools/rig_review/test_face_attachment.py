import unittest

from PIL import Image, ImageDraw

from face_attachment import attachment, surface_point, visible_feature


class FaceAttachmentTests(unittest.TestCase):
    def test_difference_uses_visible_composite_pixels_with_alpha(self):
        hidden = Image.new("RGBA", (48, 48), (235, 211, 198, 255))
        visible = hidden.convert("RGB")
        ImageDraw.Draw(visible).rectangle((24, 15, 30, 19), fill=(37, 40, 49))
        center, count = visible_feature(visible, hidden, (8, 7, 40, 36))
        self.assertEqual((center, count), ([27.5, 17.5], 35))
        self.assertEqual(visible_feature(hidden.convert("RGB"), hidden, (0, 0, 48, 48)), (None, 0))

    def test_neutral_anchor_travels_on_its_own_skin_triangle(self):
        indices = [0, 1, 2]
        skin = [(0, 0), (10, 0), (0, 8)]
        point = attachment((4, 2), indices, skin)
        self.assertIsNotNone(point)
        projected = surface_point(point, [(8, 2), (8, 12), (0, 2)])
        self.assertAlmostEqual(projected[0], 6)
        self.assertAlmostEqual(projected[1], 6)
        self.assertIsNone(attachment((11, 11), indices, skin))
