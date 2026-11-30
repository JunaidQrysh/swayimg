#!/usr/bin/env python3
"""
Prepare YOLOv5-face model for swayimg face recognition.

Published ONNX exports of YOLOv5-face (github.com/clibdev/yolov5-face
releases) have a fixed 640x640 input: the detection head contains grid sizes
of that resolution. This script removes the head (decoded by swayimg itself)
and makes the input size dynamic, so faces are detected at higher resolution.

Usage: yolov5face_dynamic.py yolov5s-face.onnx \
           ~/.local/share/swayimg/models/yolov5s-face.onnx
Requires: pip install onnx
"""

import sys

import onnx
from onnx import TensorProto, helper

HEAD = [f"/model.23/m.{i}/Conv_output_0" for i in range(3)]

model = onnx.load(sys.argv[1])
graph = model.graph

# keep only nodes needed for the raw head convolutions
need = set(HEAD)
keep = []
for node in reversed(list(graph.node)):
    if any(out in need for out in node.output):
        keep.append(node)
        need.update(i for i in node.input if i)
keep.reverse()
del graph.node[:]
graph.node.extend(keep)

used = {i for node in keep for i in node.input}
inits = [i for i in graph.initializer if i.name in used]
del graph.initializer[:]
graph.initializer.extend(inits)

del graph.output[:]
for i, name in enumerate(HEAD):
    graph.output.append(
        helper.make_tensor_value_info(
            name, TensorProto.FLOAT, [1, 48, f"h{i}", f"w{i}"]
        )
    )
dims = graph.input[0].type.tensor_type.shape.dim
for i, name in ((2, "height"), (3, "width")):
    dims[i].ClearField("dim_value")
    dims[i].dim_param = name
del graph.value_info[:]

onnx.checker.check_model(model)
onnx.save(model, sys.argv[2])
