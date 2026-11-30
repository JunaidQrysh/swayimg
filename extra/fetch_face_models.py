#!/usr/bin/env python3
"""
Download and prepare face recognition models (called by meson).

Usage: fetch_face_models.py OUT_DIR WORK_DIR
  OUT_DIR   destination for yolov5s-face.onnx and w600k_r50.onnx
  WORK_DIR  scratch directory for downloads and the python venv used
            to convert the detector (needs the onnx package)
"""

import os
import subprocess
import sys
import urllib.request
import venv
import zipfile

DETECTOR_URL = (
    "https://github.com/clibdev/yolov5-face/releases/download/"
    "1.0.0/yolov5s-face.onnx"
)
RECOGNIZER_URL = (
    "https://github.com/deepinsight/insightface/releases/download/"
    "v0.7/buffalo_l.zip"
)
RECOGNIZER_NAME = "w600k_r50.onnx"


def download(url, path):
    """Download file once, keep it across rebuilds."""
    if os.path.isfile(path):
        return
    print(f"Downloading {url}", flush=True)
    tmp = path + ".part"
    with urllib.request.urlopen(url) as rsp, open(tmp, "wb") as out:
        while chunk := rsp.read(1 << 20):
            out.write(chunk)
    os.replace(tmp, path)


def onnx_python(work_dir):
    """Python interpreter with the onnx package (system or private venv)."""
    try:
        import onnx  # noqa: F401

        return sys.executable
    except ImportError:
        pass
    env_dir = os.path.join(work_dir, "venv")
    python = os.path.join(env_dir, "bin", "python3")
    if not os.path.isfile(python):
        print("Creating venv with onnx package", flush=True)
        venv.create(env_dir, with_pip=True)
    check = subprocess.run([python, "-I", "-c", "import onnx"],
                           stderr=subprocess.DEVNULL, check=False)
    if check.returncode != 0:
        subprocess.run(
            [python, "-I", "-m", "pip", "install", "--quiet",
             "--disable-pip-version-check", "onnx"],
            check=True,
        )
    return python


def main():
    out_dir, work_dir = sys.argv[1], sys.argv[2]
    os.makedirs(out_dir, exist_ok=True)
    os.makedirs(work_dir, exist_ok=True)

    # recognizer: extract from InsightFace buffalo_l pack
    pack = os.path.join(work_dir, "buffalo_l.zip")
    download(RECOGNIZER_URL, pack)
    with zipfile.ZipFile(pack) as zf:
        member = next(n for n in zf.namelist()
                      if os.path.basename(n) == RECOGNIZER_NAME)
        tmp = os.path.join(out_dir, RECOGNIZER_NAME + ".part")
        with zf.open(member) as src, open(tmp, "wb") as dst:
            while chunk := src.read(1 << 20):
                dst.write(chunk)
        os.replace(tmp, os.path.join(out_dir, RECOGNIZER_NAME))

    # detector: strip fixed-size head, make input dynamic
    raw = os.path.join(work_dir, "yolov5s-face-raw.onnx")
    download(DETECTOR_URL, raw)
    script = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                          "yolov5face_dynamic.py")
    subprocess.run(
        [onnx_python(work_dir), "-I", script, raw,
         os.path.join(out_dir, "yolov5s-face.onnx")],
        check=True,
    )


if __name__ == "__main__":
    main()
