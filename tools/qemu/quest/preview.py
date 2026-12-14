#!/usr/bin/env python3
"""Serve the latest Quest QEMU scanout to the headset browser over ADB reverse."""

import argparse
import hashlib
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path
import re
import shlex
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--serial", help="ADB device serial")
    parser.add_argument("--port", type=int, default=8795)
    parser.add_argument("--frame", default="/data/local/tmp/hakios-virgl-vulkan/preview.ppm")
    # --raw WxH: FRAME is the guest's framebuffer as pmemsave wrote it (BGRX rows, as the loader's ramfb panel has
    # them: "display 800 x 600 at fc7a0000"), made a PPM here (full-metal runs: display.ppm never fires there)
    parser.add_argument("--raw", help="FRAME is raw BGRX of this size, e.g. 800x600")
    # --local: FRAME is a file on this machine (a Mac run's screendump), not on the headset
    parser.add_argument("--local", action="store_true", help="FRAME is a local file, not one on the headset")
    args = parser.parse_args()
    page = Path(__file__).with_suffix(".html").read_bytes()
    adb = ["adb"] + (["-s", args.serial] if args.serial else [])
    target = f"tcp:{args.port}"
    command = adb + ["exec-out", "cat " + shlex.quote(args.frame)]

    class Preview(BaseHTTPRequestHandler):
        def do_GET(self):
            if self.path == "/":
                self.send_payload("text/html; charset=utf-8", page)
            elif self.path == "/frame":
                try:
                    data = Path(args.frame).read_bytes() if args.local else subprocess.check_output(command, stderr=subprocess.DEVNULL, timeout=2)
                    if args.raw:
                        w, h = (int(n) for n in args.raw.split("x"))
                        if len(data) < w * h * 4:
                            raise OSError("short frame")
                        rgb = bytearray(w * h * 3)
                        rgb[0::3] = data[2:w * h * 4:4]
                        rgb[1::3] = data[1:w * h * 4:4]
                        rgb[2::3] = data[0:w * h * 4:4]
                        data = b"P6\n%d %d\n255\n" % (w, h) + bytes(rgb)
                except (subprocess.SubprocessError, OSError):
                    self.send_error(503, "Waiting for guest scanout")
                    return
                header = re.match(rb"P6\n([0-9]+) ([0-9]+)\n255\n", data)
                if header is None or len(data) != header.end() + 3 * int(header[1]) * int(header[2]):
                    self.send_error(503, "Incomplete guest scanout")
                    return
                etag = '"' + hashlib.blake2s(data, digest_size=12).hexdigest() + '"'
                self.send_payload("application/octet-stream", data, etag)
            else:
                self.send_error(404)

        def log_message(self, format, *args):
            pass

        def send_payload(self, content_type, data, etag=None):
            unchanged = etag is not None and self.headers.get("If-None-Match") == etag
            self.send_response(304 if unchanged else 200)
            self.send_header("Content-Type", content_type)
            self.send_header("Content-Length", str(len(data)))
            self.send_header("Cache-Control", "no-store")
            if etag is not None:
                self.send_header("ETag", etag)
            self.end_headers()
            if not unchanged:
                self.wfile.write(data)

    with HTTPServer(("127.0.0.1", args.port), Preview) as server:
        subprocess.run(adb + ["reverse", "--no-rebind", target, target], check=True)
        try:
            print(f"Open http://127.0.0.1:{args.port}/ in the Quest browser", flush=True)
            server.serve_forever()
        except KeyboardInterrupt:
            pass
        finally:
            subprocess.run(adb + ["reverse", "--remove", target], check=False)


if __name__ == "__main__":
    main()
