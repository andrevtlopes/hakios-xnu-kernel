#!/usr/bin/env python3
"""Serve the latest Quest QEMU scanout to the headset browser over ADB reverse."""

import argparse
from http.server import BaseHTTPRequestHandler, HTTPServer
import re
import shlex
import subprocess

PAGE = b"""<!doctype html>
<meta charset="utf-8">
<title>HakiOS scanout</title>
<style>
 html,body { margin:0; background:#111; color:white; height:100%; }
 body { display:grid; place-items:center; font:16px system-ui; }
 canvas { width:min(100vw, 133vh); height:auto; max-height:100vh; object-fit:contain; }
 [hidden] { display:none }
</style>
<canvas hidden></canvas><p>Waiting for guest scanout</p>
<script>
const canvas = document.querySelector("canvas");
const status = document.querySelector("p");
const context = canvas.getContext("2d");
async function frame() {
  try {
    const response = await fetch("/frame", {cache:"no-store"});
    if (response.ok) {
      const pixels = new Uint8Array(await response.arrayBuffer());
      const header = new TextDecoder().decode(pixels.subarray(0,64)).match(/^P6\\n(\\d+) (\\d+)\\n255\\n/);
      if (!header) throw new Error("Invalid frame");
      const [,w,h] = header.map(Number);
      if (pixels.length !== header[0].length + w*h*3) throw new Error("Incomplete frame");
      if (canvas.width !== w || canvas.height !== h) {
        canvas.width = w;
        canvas.height = h;
      }
      const image = context.createImageData(w,h);
      for (let s=header[0].length,d=0; s<pixels.length; s+=3,d+=4) {
        image.data[d]=pixels[s]; image.data[d+1]=pixels[s+1]; image.data[d+2]=pixels[s+2];
        image.data[d+3]=255;
      }
      context.putImageData(image,0,0);
      canvas.hidden = false;
      status.hidden = true;
    }
  } catch (error) {
    console.debug(error);
  } finally {
    setTimeout(frame,250);
  }
}
frame();
</script>
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--serial", help="ADB device serial")
    parser.add_argument("--port", type=int, default=8795)
    parser.add_argument("--frame", default="/data/local/tmp/hakios-virgl-vulkan/preview.ppm")
    args = parser.parse_args()
    adb = ["adb"] + (["-s", args.serial] if args.serial else [])
    target = f"tcp:{args.port}"
    command = adb + ["exec-out", "cat " + shlex.quote(args.frame)]

    class Preview(BaseHTTPRequestHandler):
        def do_GET(self):
            if self.path == "/":
                self.send_payload("text/html; charset=utf-8", PAGE)
            elif self.path == "/frame":
                try:
                    data = subprocess.check_output(command, stderr=subprocess.DEVNULL, timeout=2)
                except (subprocess.SubprocessError, OSError):
                    self.send_error(503, "Waiting for guest scanout")
                    return
                header = re.match(rb"P6\n([0-9]+) ([0-9]+)\n255\n", data)
                if header is None or len(data) != header.end() + 3 * int(header[1]) * int(header[2]):
                    self.send_error(503, "Incomplete guest scanout")
                    return
                self.send_payload("application/octet-stream", data)
            else:
                self.send_error(404)

        def log_message(self, format, *args):
            pass

        def send_payload(self, content_type, data):
            self.send_response(200)
            self.send_header("Content-Type", content_type)
            self.send_header("Content-Length", str(len(data)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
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
