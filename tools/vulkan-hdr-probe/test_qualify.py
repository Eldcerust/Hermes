"""Regression checks using small HEVC streams decoded by real FFmpeg."""

import os
from pathlib import Path
import subprocess
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

from qualify import encode_case, probe_capabilities


class QualificationTest(unittest.TestCase):
    def test_sdr_and_hdr_bitstream_and_decode(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            emitter = root / "check_encode_input"
            emitter.write_text(
                '#!/bin/sh\nfor output do :; done\ncp "$HERMES_HEVC_FIXTURE" "$output"\n'
                'printf "first packet: 4.125 ms from first submission\n"\n'
                'printf "12.0 submissions/s including drain\\n"\n'
            )
            emitter.chmod(0o755)
            for mode in ("sdr", "pq"):
                expected_format = "yuv420p10le" if mode == "pq" else "yuv420p"
                tags = "colorprim=bt709:transfer=bt709:colormatrix=bt709"
                if mode == "pq":
                    tags = ("colorprim=bt2020:transfer=smpte2084:colormatrix=bt2020nc:"
                            "master-display=G(8500,39850)B(6550,2300)R(35400,14600)"
                            "WP(15635,16450)L(10000000,1):max-cll=1000,400")
                fixture = root / f"{mode}.hevc"
                subprocess.run([
                    "ffmpeg", "-nostdin", "-v", "error", "-f", "lavfi", "-i", "testsrc2=size=64x64:rate=12",
                    "-frames:v", "12", "-threads", "1", "-c:v", "libx265", "-pix_fmt", expected_format,
                    "-x265-params", f"pools=none:frame-threads=1:log-level=error:bframes=0:range=limited:{tags}",
                    "-f", "hevc", fixture,
                ], check=True, timeout=30)
                result = self.run_case(root, mode, fixture, mode)
                self.assertTrue(result["passed"], result)
                self.assertEqual(result["decoded_frames"], 12)
                self.assertEqual(result["bitstream"]["stream"]["pix_fmt"], expected_format)
                self.assertEqual(result["first_packet_ms"], 4.125)

            result = self.run_case(root, "pq", root / "sdr.hevc", "sdr-as-pq")
            self.assertFalse(result["passed"])
            self.assertEqual(result["decoded_frames"], 12)
            self.assertIn("mastering_max_luminance", result["bitstream"]["mismatches"])

            result = self.run_case(root, "sdr", root / "sdr.hevc", "wrong-frame-count", seconds=2)
            self.assertFalse(result["passed"])
            self.assertEqual(result["bitstream"]["mismatches"], {})
            self.assertEqual(result["decoded_frames"], 12)

    def test_capabilities_with_and_without_radv_override(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            probe = root / "check_scanout_import"
            probe.write_text(
                '#!/bin/sh\nenabled=0\n'
                '[ "$RADV_EXPERIMENTAL" = video_encode ] && enabled=1\n'
                'printf "capability.VK_KHR_video_encode_h265=%s\n" "$enabled"\n'
                'printf "capability.driver_info=Mesa test\ncapability.vcn_firmware_version=123\n"\n'
            )
            probe.chmod(0o755)
            with patch.dict(os.environ, {"RADV_EXPERIMENTAL": "video_encode"}):
                report = probe_capabilities(root, root, Path("/dev/dri/renderD128"))
            stock = report["without_radv_overrides"]["reported"]
            current = report["current_environment"]["reported"]
            self.assertFalse(stock["VK_KHR_video_encode_h265"])
            self.assertTrue(current["VK_KHR_video_encode_h265"])
            self.assertEqual(stock["driver_info"], "Mesa test")
            self.assertEqual(stock["vcn_firmware_version"], 123)

    @staticmethod
    def run_case(root, mode, fixture, name, seconds=1):
        output = root / name
        output.mkdir()
        args = SimpleNamespace(output=output, render_node=Path("/dev/dri/renderD128"), seconds=seconds)
        with patch.dict(os.environ, {"HERMES_HEVC_FIXTURE": str(fixture)}):
            return encode_case(args, (mode, 64, 64, 12), root)


if __name__ == "__main__":
    unittest.main()
