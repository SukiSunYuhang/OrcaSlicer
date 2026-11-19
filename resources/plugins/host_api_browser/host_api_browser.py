# /// script
# requires-python = ">=3.12"
# dependencies = ["numpy"]
# [tool.orcaslicer.plugin]
# name = "Host API Browser"
# description = "Browse the registered orca.host tree and run calls that already have arguments."
# author = "OrcaSlicer"
# version = "1.0.0"
# ///

import ast
import contextlib
import inspect
import io
import traceback
from pathlib import Path

import numpy as np
import orca


def _doc_lines(obj):
    doc = inspect.getdoc(obj) if obj is not None else None
    return [] if not doc else str(doc).splitlines()


def _example(obj):
    for line in _doc_lines(obj):
        stripped = line.strip()
        if stripped.startswith("Example:"):
            return stripped.split(":", 1)[1].strip()
    return ""


def _signature(obj):
    # Prefer the shortest real overload, so a call like rotate(angle) is offered
    # instead of the pybind "*args" summary or a later overload that needs an object.
    chosen = ""
    chosen_count = None
    for line in _doc_lines(obj):
        stripped = line.strip()
        if not stripped or stripped.startswith("Example:") or stripped.startswith("Initialize self"):
            continue
        if stripped.lower().startswith("overloaded"):
            continue
        if stripped[0].isdigit():
            dot = stripped.find(".")
            if 0 < dot < 4:
                stripped = stripped[dot + 1:].strip()
        start = stripped.find("(")
        end = stripped.rfind(")")
        if start <= 0 or end < start:
            continue
        # A signature starts with one name. A sentence such as "on_message(data) runs when ..." does not.
        head = stripped[:start].strip()
        if not head.isidentifier():
            continue
        expected = getattr(obj, "__name__", "") or ""
        if expected and head != expected:
            continue
        count = 0
        for part in _split_top_level(stripped[start + 1:end]):
            part = part.strip()
            if not part or part.startswith("*"):
                continue
            name = part.split("=", 1)[0].split(":", 1)[0].strip()
            if name in ("self", "cls"):
                continue
            count += 1
        if count == 0:
            continue
        if chosen_count is None or count < chosen_count:
            chosen = stripped
            chosen_count = count
    return chosen


def _split_top_level(text):
    parts = []
    buf = []
    depth = 0
    quote = ""
    for char in text:
        if quote:
            buf.append(char)
            if char == quote:
                quote = ""
            continue
        if char in "'\"":
            quote = char
            buf.append(char)
            continue
        if char in "([{":
            depth += 1
        elif char in ")]}":
            depth = max(0, depth - 1)
        if char == "," and depth == 0:
            parts.append("".join(buf))
            buf = []
            continue
        buf.append(char)
    if buf:
        parts.append("".join(buf))
    return parts


def _class_example(cls):
    return _example(cls) or _example(getattr(cls, "__init__", None))


def _signature_owner(cls):
    init = getattr(cls, "__init__", None)
    if "(" in _signature(init):
        return init
    if "(" in _signature(cls):
        return cls
    return None


def _split_default(part):
    depth = 0
    quote = ""
    for index, char in enumerate(part):
        if quote:
            if char == quote:
                quote = ""
            continue
        if char in "'\"":
            quote = char
            continue
        if char in "([{":
            depth += 1
        elif char in ")]}":
            depth = max(0, depth - 1)
        elif char == "=" and depth == 0:
            return part[:index], part[index + 1:].strip()
    return part, None


# Plain-language notes for parameters whose names are not self-explanatory.
# The example is shown separately and, when the binding has no default, is also the starting value.
_PARAM_HELP = {
    ("Point", "x"): "横坐标，整数。1 个单位是 0.000001 毫米，1000000 才是 1 毫米。",
    ("Point", "y"): "纵坐标，单位和 x 相同。",
    ("TriangleMesh", "index"): "从 0 开始的序号。顶点个数或三角形个数范围内的一个整数。",
    ("Polygon", "point"): "要检测的点，写成 (x, y)。整数，1000000 等于 1 毫米。",
    ("Polygon", "x"): "沿横向移动的距离，整数，单位同 Point。1000000 大约是向右 1 毫米。",
    ("Polygon", "y"): "沿纵向移动的距离，整数，单位同 x。",
    ("Polygon", "angle"): "逆时针转过的弧度，不是角度。1.5708 大约是 90 度，3.1416 大约是 180 度。",
    ("Polygon", "center"): "绕着哪一个点转，写成 (x, y)，单位同 Point。",
    ("Polygon", "tolerance"): "允许离开原来边线的距离，整数，单位同 Point。1000 大约是 0.001 毫米。",
    ("Polygon", "delta"): "向外扩的距离，整数，单位同 Point。负数是向内缩。1000000 大约是 1 毫米。",
    ("Polygon", "points"): "顶点，按顺序至少 3 个，每个写成 (x, y)。1000000 等于 1 毫米。",
    ("ExPolygon", "contour"): "形状最外面的一圈边界。按顺序写至少 3 个点，每个点是 (x, y)。坐标是整数，1000000 等于 1 毫米。方向写反了也会自动调成逆时针。下面的例子是边长 1 毫米的正方形。",
    ("ExPolygon", "holes"): "外圈里面要挖掉的孔。没有孔就填 None。有孔时写成多圈，每一圈也是一串 (x, y)。",
    ("ExPolygon", "point"): "要检测的点，写成 (x, y)。整数，1000000 等于 1 毫米。点落在孔里不算在形状内。",
    ("ExPolygon", "x"): "沿横向移动的距离，整数，单位同 Point。1000000 大约是向右 1 毫米。",
    ("ExPolygon", "y"): "沿纵向移动的距离，整数，单位同 x。",
    ("ExPolygon", "angle"): "逆时针转过的弧度，不是角度。1.5708 大约是 90 度。",
    ("ExPolygon", "center"): "绕着哪一个点转，写成 (x, y)，单位同 Point。",
    ("ExPolygon", "factor"): "缩放倍数。1 是保持原样，2 是放大到两倍。",
    ("ExPolygon", "tolerance"): "允许离开原来边线的距离，整数，单位同 Point。1000 大约是 0.001 毫米。",
    ("ExPolygon", "delta"): "向外扩的距离，整数，单位同 Point。负数是向内缩。1000000 大约是 1 毫米。",
    ("ExPolygon", "other"): "另一块形状的外圈，写法和 contour 一样：按顺序的 (x, y)。这块没有孔。",
    ("Surface", "surface_type"): "表面种类，取 SurfaceType 里的一项，例如顶面是 stTop，底面是 stBottom。",
    ("Surface", "expolygon"): "这块表面的外圈，写法和 contour 一样：按顺序至少 3 个 (x, y)。1000000 等于 1 毫米。",
    ("SurfaceCollection", "expolygons"): "多块表面的外圈。每块是一串 (x, y)。空列表 [] 会清空这组表面。",
    ("SurfaceCollection", "surface_type"): "这组表面的种类，取 SurfaceType 里的一项，例如 stTop。",
    ("create_window", "html"): "窗口里要显示的 HTML 文本。",
    ("create_window", "title"): "窗口标题。",
    ("create_window", "width"): "窗口宽度，单位像素。",
    ("create_window", "height"): "窗口高度，单位像素。",
    ("create_window", "on_message"): "页面发消息时要调用的函数。没有就填 None。",
    ("UiWindow", "data"): "发给窗口页面的内容。可以是一段文本，也可以是一个字典。",
    ("Surface", "surface_type"): "表面种类。填 stTop、stBottom、stInternal 这些名字，带引号。",
}

# How a typed literal is turned into the object the binding actually accepts.
_PARAM_SHAPE = {
    ("Polygon", "point"): "point",
    ("Polygon", "center"): "point",
    ("Polygon", "points"): "points",
    ("ExPolygon", "contour"): "polygon",
    ("ExPolygon", "holes"): "polygons",
    ("ExPolygon", "point"): "point",
    ("ExPolygon", "center"): "point",
    ("ExPolygon", "other"): "expolygon",
    ("Surface", "expolygon"): "expolygon",
    ("SurfaceCollection", "expolygons"): "expolygons",
}

# Used only when the binding itself records no default and no Example value.
_PARAM_SAMPLE = {
    ("Point", "x"): "1",
    ("Point", "y"): "2",
    ("TriangleMesh", "index"): "0",
    ("Polygon", "x"): "1000000",
    ("Polygon", "y"): "0",
    ("Polygon", "angle"): "1.5708",
    ("Polygon", "factor"): "2",
    ("Polygon", "tolerance"): "1000",
    ("Polygon", "delta"): "1000000",
    ("Polygon", "point"): "(0, 0)",
    ("Polygon", "points"): "[(0, 0), (1000000, 0), (0, 1000000)]",
    ("ExPolygon", "contour"): "[(0, 0), (1000000, 0), (1000000, 1000000), (0, 1000000)]",
    ("ExPolygon", "holes"): "None",
    ("ExPolygon", "point"): "(0, 0)",
    ("ExPolygon", "other"): "[(0, 0), (1000000, 0), (1000000, 1000000), (0, 1000000)]",
    ("Surface", "expolygon"): "[(0, 0), (1000000, 0), (1000000, 1000000), (0, 1000000)]",
    ("ExPolygon", "x"): "1000000",
    ("ExPolygon", "y"): "0",
    ("ExPolygon", "angle"): "1.5708",
    ("ExPolygon", "factor"): "2",
    ("ExPolygon", "tolerance"): "1000",
    ("ExPolygon", "delta"): "1000000",
    ("SurfaceCollection", "expolygons"): "[]",
    ("create_window", "html"): '"<p>Hello</p>"',
    ("create_window", "on_message"): "None",
    ("create_window", "on_close"): "None",
    ("UiWindow", "data"): '"你好"',
    ("Surface", "surface_type"): '"stTop"',
}


def _fields_of(obj, example, group, owner):
    signature = _signature(obj)
    start = signature.find("(")
    end = signature.rfind(")")
    if start < 0 or end < start:
        return []
    example_values = list(_literal_args(example)) if example else []
    fields = []
    position = 0
    for part in _split_top_level(signature[start + 1:end]):
        part = part.strip()
        if not part or part.startswith("*"):
            continue
        head, default = _split_default(part)
        name = head.split(":", 1)[0].strip()
        if not name or name in ("self", "cls"):
            continue
        if default is None and position < len(example_values):
            default = repr(example_values[position])
        position += 1
        key = (owner, name)
        if default is None:
            default = _PARAM_SAMPLE.get(key)
        fields.append({
            "name": name,
            "group": group,
            "value": default or "",
            "help": _PARAM_HELP.get(key, ""),
            "example": default or _PARAM_SAMPLE.get(key, ""),
            "shape": _PARAM_SHAPE.get(key, ""),
        })
    return fields


def _ctor_fields(cls):
    if _from_model(cls):
        return []
    owner = _signature_owner(cls)
    if owner is None:
        return []
    class_name = getattr(cls, "__name__", "object")
    return _fields_of(owner, _class_example(cls), class_name, class_name)


# These types are not constructed from text. The page supplies the object they act on.
_OBJECT_TYPES = {"ModelObject", "ModelVolume", "ModelInstance"}
_PRINT_GRAPH = {
    "PrintObject", "Layer", "LayerRegion", "SurfaceCollection", "PrintRegion",
    "ExtrusionEntity", "ExtrusionEntityCollection", "ExtrusionPath", "ExtrusionLoop", "ExtrusionMultiPath",
}
_LAYER_TYPES = _PRINT_GRAPH - {"PrintObject"}
_PLATE_TYPES = {"Print"}
_PRESET_TYPES = {"Preset", "PresetCollection"}
_HOST_TYPES = {"Model", "PresetBundle", "Plater"}
_WINDOW_TYPES = {"UiWindow"}
_PROGRESS_TYPES = {"ProgressDialog"}
# pybind still advertises a copy __init__, but calling it raises "No constructor defined".
_FROM_MODEL = {"BoundingBox", "TriangleMesh"}
_session = {"demo": None, "progress": None}
_COLLECTIONS = ("prints", "printers", "filaments", "sla_prints", "sla_materials")


def _subject(kind, obj, parent):
    if kind == "class":
        return getattr(obj, "__name__", "")
    if inspect.isclass(parent):
        return parent.__name__
    return ""


def _pick(name, value, help_text):
    return {
        "name": name,
        "group": "",
        "value": value,
        "help": help_text,
        "example": value,
        "shape": "",
        "role": "pick",
    }


def _pick_fields(subject):
    fields = []
    if subject in _LAYER_TYPES:
        fields.append(_pick("layer", "0", "锁定图形的第几层，从 0 开始，自下而上。"))
    if subject in _LAYER_TYPES and subject != "Layer":
        fields.append(_pick("region", "0", "这一层的第几个区域，从 0 开始。"))
    if subject == "ModelVolume":
        fields.append(_pick("volume", "0", "锁定图形的第几个部件，从 0 开始。"))
    if subject == "ModelInstance":
        fields.append(_pick("instance", "0", "锁定图形的第几个副本，从 0 开始。"))
    if subject in ("ExtrusionEntity", "ExtrusionEntityCollection", "ExtrusionPath", "ExtrusionLoop", "ExtrusionMultiPath"):
        fields.append(_pick("which", '"perimeters"', "perimeters 是轮廓，fills 是填充。"))
    if subject in ("ExtrusionEntity", "ExtrusionPath", "ExtrusionLoop", "ExtrusionMultiPath"):
        fields.append(_pick("index", "0", "这一组里的第几条。Path 按展开后的路径计，其余按 entities 计。"))
    if subject in _PRESET_TYPES:
        fields.append(_pick("collection", '"prints"', "prints、printers、filaments、sla_prints、sla_materials 之一。"))
    if subject == "TriangleMesh":
        fields.append(_pick("volume", "0", "锁定图形的第几个部件，从 0 开始。网格从它的 mesh() 取。"))
    return fields


def _is_enum(obj):
    return inspect.isclass(obj) and hasattr(obj, "__entries")


def _live_subject(name):
    return name in _OBJECT_TYPES or name in _PRINT_GRAPH or name in _PLATE_TYPES or name in _PRESET_TYPES or name in _HOST_TYPES or name in _WINDOW_TYPES or name in _PROGRESS_TYPES


def _from_model(cls):
    return inspect.isclass(cls) and getattr(cls, "__name__", "") in _FROM_MODEL


def _unconstructible_class(cls):
    # No py::init, and no live object this page can bind the call to.
    # BoundingBox and TriangleMesh are the exception: the page borrows one from the locked model.
    return inspect.isclass(cls) and not _from_model(cls) and _signature_owner(cls) is None and not _live_subject(getattr(cls, "__name__", ""))


def _blurb(name, kind, parent):
    subject = name if kind == "class" else (parent.__name__ if inspect.isclass(parent) else "")
    if kind == "class" and name == "BoundingBox":
        return "没有构造函数。对网格、部件、副本、图形或模型调用 bounding_box()，返回的就是它。再读 defined、min、max、size、center、radius。"
    if kind == "class" and name == "TriangleMesh":
        return "没有构造函数。部件的 mesh() 会返回它。"
    if inspect.isclass(parent) and parent.__name__ == "BoundingBox" and kind in ("property", "method"):
        return "BoundingBox 没有构造函数。这一项读的是当前锁定图形的 bounding_box()。"
    if inspect.isclass(parent) and parent.__name__ == "TriangleMesh" and kind in ("property", "method"):
        return "TriangleMesh 没有构造函数。这一项用的是锁定图形某个部件的 mesh()。"
    if kind in ("property", "method") and _unconstructible_class(parent):
        return parent.__name__ + " 没有构造函数，不能在这里单独调用 " + name + "。"
    if subject == "UiWindow":
        if kind == "class":
            return "不能新建。先调用 create_window 打开一个窗口，下面的方法都作用在最近打开的那个窗口上。"
        if name == "post":
            return "把 data 发给最近一次 create_window 打开的窗口。"
        if name == "close":
            return "关闭最近一次 create_window 打开的窗口。"
        if name == "is_open":
            return "最近一次 create_window 打开的窗口是否还开着。"
        return "最近一次 create_window 打开的窗口编号。"
    if kind == "class" and name == "SurfaceType":
        return "一组表面种类的名字。点下面的 stTop、stBottom 这些项查看，这个类型本身不能调用。"
    if subject in _OBJECT_TYPES or subject in _PRINT_GRAPH:
        if kind == "class":
            return name + " 不能新建。先在页面上锁定一个图形，它的方法才作用在这个图形上。"
        if subject == "SurfaceCollection":
            return "作用在锁定图形某一层、某个区域的 slices 上，调用 " + name + "。没有锁定图形时是灰的。"
        if subject in _OBJECT_TYPES:
            return "作用在页面上锁定的模型，调用 " + name + "。不用先切片。没有锁定图形时是灰的。"
        return "作用在页面上锁定的图形，调用 " + name + "。没有切出来的层时是灰的。"
    if subject in _PRESET_TYPES:
        if kind == "class":
            return name + " 不能新建。下面的方法作用在所选预设集合上。"
        return "作用在 collection 指定的预设集合上，调用 " + name + "。"
    if subject in _HOST_TYPES:
        if kind == "class":
            return "当前" + name + "。不用填构造参数，直接调用下面的方法。"
        return "作用在当前的 " + subject + " 上，调用 " + name + "。"
    if subject in _PROGRESS_TYPES and kind != "class":
        return "作用在最近一次打开的进度框上，调用 " + name + "。先调用 create_progress_dialog 或 ProgressDialog。"
    if subject in _PLATE_TYPES:
        if kind == "class":
            return "当前盘子的打印。不用选中某一个模型。"
        return "作用在当前盘子的打印上，调用 " + name + "。"
    if kind == "property" and inspect.isclass(parent):
        return name + " 自己没有参数。下面填的是创建一个 " + parent.__name__ + " 要用的值，Run 再读取它的 " + name + "。"
    if kind == "method" and inspect.isclass(parent):
        return "在一个 " + parent.__name__ + " 上调用 " + name + "。带类名的一组用来创建对象，标成「参数」的一组传给 " + name + "。"
    if kind == "class":
        return "创建一个 " + name + "。下面每一栏是它的一个构造参数。"
    if kind == "function":
        return "调用 " + name + "。下面每一栏是它的一个参数。"
    if kind == "value":
        return "这是一个值。Run 会把它打印出来。"
    return ""


def _is_property(obj):
    if isinstance(obj, property):
        return True
    return "property" in type(obj).__name__.lower()


def _kind(obj, parent_is_class):
    if inspect.ismodule(obj):
        return "module"
    if inspect.isclass(obj):
        return "class"
    if _is_property(obj):
        return "property"
    if inspect.isroutine(obj) or callable(obj):
        return "method" if parent_is_class else "function"
    return "value"


def _node_fields(obj, kind, parent):
    subject = _subject(kind, obj, parent)
    picks = _pick_fields(subject) if kind in ("method", "property") else []
    if kind == "class":
        return _ctor_fields(obj)
    if kind == "property" and inspect.isclass(parent):
        return picks + _ctor_fields(parent)
    if kind == "method" and inspect.isclass(parent):
        return picks + _ctor_fields(parent) + _fields_of(obj, _example(obj), "", parent.__name__)
    if kind == "function":
        return _fields_of(obj, _example(obj), "", getattr(obj, "__name__", ""))
    return []


def _walk(obj, name, path, parent_is_class, seen):
    kind = _kind(obj, parent_is_class)
    parent = None if "." not in path else _parent_object(path)
    subject = _subject(kind, obj, parent)
    needs_model = subject in _OBJECT_TYPES or subject in _PRINT_GRAPH or subject in _FROM_MODEL
    needs_print = subject in _PRINT_GRAPH
    needs_window = subject in _WINDOW_TYPES and kind != "class"
    bound = needs_model or subject in _PLATE_TYPES or subject in _PRESET_TYPES or subject in _HOST_TYPES
    unconstructible = kind == "class" and (_from_model(obj) or _signature_owner(obj) is None or _is_enum(obj) or subject in _WINDOW_TYPES)
    # A property of a type this page cannot construct, and cannot borrow either.
    needs_instance = kind in ("property", "method") and inspect.isclass(parent) and _unconstructible_class(parent) and not _from_model(parent)
    node = {
        "id": path,
        "name": name,
        "kind": kind,
        "blurb": _blurb(name, kind, parent),
        "fields": _node_fields(obj, kind, parent),
        "needs_model": needs_model,
        "needs_print": needs_print,
        "needs_layers": subject in _LAYER_TYPES,
        "needs_window": needs_window,
        "runnable": kind != "module" and not unconstructible and not needs_instance and not (kind == "class" and bound),
        "children": [],
    }
    if kind in ("module", "class"):
        identity = id(obj)
        if identity in seen:
            return node
        seen.add(identity)
        for child_name in sorted(dir(obj)):
            if child_name.startswith("_"):
                continue
            try:
                child = getattr(obj, child_name)
            except Exception:
                continue
            if inspect.ismodule(child) and not str(getattr(child, "__name__", "")).startswith("orca"):
                continue
            node["children"].append(_walk(child, child_name, path + "." + child_name, kind == "class", seen))
    return node


def _parent_object(path):
    parent_path, _, _ = path.rpartition(".")
    return _resolve(parent_path) if parent_path else orca


def _resolve(path):
    obj = orca
    for part in path.split("."):
        obj = getattr(obj, part)
    return obj


def _literal_args(example):
    if not example:
        return ()
    value = ast.literal_eval("(" + example + ",)")
    if not isinstance(value, tuple):
        return (value,)
    return value


def _parse_literal(text, name):
    text = str(text or "").strip()
    if not text:
        raise ValueError("Enter a value for " + name + ".")
    try:
        return ast.literal_eval(text)
    except (ValueError, SyntaxError):
        pass
    if text[:1] not in "[({'\"'" and "," in text:
        try:
            return ast.literal_eval("(" + text + ",)")
        except (ValueError, SyntaxError):
            pass
    raise ValueError(name + " must be a value such as 1, (0, 0, 0) or \"text\".")


def _is_number(value):
    return isinstance(value, (int, float)) and not isinstance(value, bool)


def _is_point(value):
    return isinstance(value, (list, tuple)) and len(value) == 2 and all(_is_number(item) for item in value)


def _is_ring(value):
    return isinstance(value, (list, tuple)) and len(value) >= 3 and all(_is_point(item) for item in value)


def _as_point(value, name):
    if isinstance(value, orca.host.Point):
        return value
    if not _is_point(value):
        raise ValueError(name + " 要写成 (x, y)，例如 (0, 0)。")
    return orca.host.Point(int(value[0]), int(value[1]))


def _ring_array(value):
    return np.asarray([[int(point[0]), int(point[1])] for point in value], dtype=np.int64)


def _as_polygon(value, name):
    if isinstance(value, orca.host.Polygon):
        return value
    if not _is_ring(value):
        raise ValueError(name + " 要按顺序写至少 3 个点，例如 [(0, 0), (1000000, 0), (0, 1000000)]。")
    polygon = orca.host.Polygon()
    polygon.set_points(_ring_array(value))
    return polygon


def _as_expolygon(value, name):
    if isinstance(value, orca.host.ExPolygon):
        return value
    if not _is_ring(value):
        raise ValueError(name + " 要写成一圈点，例如 [(0, 0), (1000000, 0), (1000000, 1000000), (0, 1000000)]。")
    return orca.host.ExPolygon(_as_polygon(value, name), None)


def _materialize(value, shape, name):
    if shape == "point":
        return _as_point(value, name)
    if shape == "polygon":
        return _as_polygon(value, name)
    if shape == "points":
        if not isinstance(value, (list, tuple)) or len(value) < 3 or not all(_is_point(item) for item in value):
            raise ValueError(name + " 要按顺序写至少 3 个点，例如 [(0, 0), (1000000, 0), (0, 1000000)]。")
        return _ring_array(value)
    if shape == "polygons":
        if value is None:
            return None
        if isinstance(value, (list, tuple)) and (len(value) == 0 or _is_ring(value[0])):
            return [_as_polygon(ring, name) for ring in value]
        raise ValueError(name + " 没有孔就填 None。有孔时每一圈单独写成一串点。")
    if shape == "expolygon":
        return _as_expolygon(value, name)
    if shape == "expolygons":
        if not isinstance(value, (list, tuple)):
            raise ValueError(name + " 要写成列表。没有表面就填 []。")
        return [_as_expolygon(item, name) for item in value]
    if name == "surface_type" and isinstance(value, str):
        member = getattr(orca.host.SurfaceType, value, None)
        if member is None:
            member = getattr(orca.host, value, None)
        if member is None:
            raise ValueError(name + " 要填表面种类的名字，例如 \"stTop\"。")
        return member
    return value


def _field_values(fields):
    values = []
    for field in fields:
        if field.get("role") == "pick":
            continue
        name = str(field.get("name") or "value")
        values.append(_materialize(_parse_literal(field.get("value"), name), field.get("shape") or "", name))
    return values


def _pick_int(fields, name):
    for field in fields:
        if field.get("role") == "pick" and field.get("name") == name:
            value = _parse_literal(field.get("value"), name)
            if isinstance(value, bool) or not isinstance(value, int):
                raise ValueError(name + " 要是从 0 开始的整数。")
            return value
    return 0


def _pick_text(fields, name, default):
    for field in fields:
        if field.get("role") == "pick" and field.get("name") == name:
            value = _parse_literal(field.get("value"), name)
            if not isinstance(value, str) or not value:
                raise ValueError(name + " 要是一段文字。")
            return value
    return default


def _locked_state():
    state = orca.host.ui.locked_object()
    if state.get("busy"):
        raise ValueError("正在切片，等它停下来再调用。")
    model_id = int(state.get("id") or 0)
    model_name = str(state.get("name") or "") or ("#" + str(model_id))
    if not model_id:
        raise ValueError("先在页面上锁定一个图形。")
    return model_id, model_name


def _locked_model_object():
    model_id, model_name = _locked_state()
    for obj in orca.host.model().objects():
        if int(obj.id()) == model_id:
            return obj, model_name
    raise ValueError("锁定的图形已经不在盘子上。")


def _model_receiver(subject, fields):
    _, model_name = _locked_state()
    obj = orca.host.ui.selected_print_object()
    if obj is None:
        raise ValueError("「" + model_name + "」还没有进入当前打印。先切片，等这个图形准备好。")
    if subject == "PrintObject":
        return obj
    layers = obj.layers()
    layer_index = _pick_int(fields, "layer")
    if layer_index < 0 or layer_index >= len(layers):
        raise ValueError("「" + model_name + "」有 " + str(len(layers)) + " 层，layer 要落在这个范围内。")
    layer = layers[layer_index]
    if subject == "Layer":
        return layer
    regions = layer.regions()
    region_index = _pick_int(fields, "region")
    if region_index < 0 or region_index >= len(regions):
        raise ValueError("这一层有 " + str(len(regions)) + " 个区域，region 要落在这个范围内。")
    region = regions[region_index]
    if subject == "LayerRegion":
        return region
    if subject == "PrintRegion":
        return region.region()
    if subject == "SurfaceCollection":
        return region.slices
    return _extrusion_receiver(region, subject, fields)


def _object_receiver(subject, fields):
    obj, model_name = _locked_model_object()
    if subject == "ModelObject":
        return obj
    if subject == "ModelVolume":
        volumes = obj.volumes()
        index = _pick_int(fields, "volume")
        if index < 0 or index >= len(volumes):
            raise ValueError("「" + model_name + "」有 " + str(len(volumes)) + " 个部件，volume 要落在这个范围内。")
        return volumes[index]
    instances = obj.instances()
    index = _pick_int(fields, "instance")
    if index < 0 or index >= len(instances):
        raise ValueError("「" + model_name + "」有 " + str(len(instances)) + " 个副本，instance 要落在这个范围内。")
    return instances[index]


def _extrusion_receiver(region, subject, fields):
    which = _pick_text(fields, "which", "perimeters")
    if which == "perimeters":
        collection = region.perimeters
    elif which == "fills":
        collection = region.fills
    else:
        raise ValueError("which 要是 perimeters 或 fills。")
    if subject == "ExtrusionEntityCollection":
        return collection
    items = collection.flatten_paths() if subject == "ExtrusionPath" else collection.entities
    index = _pick_int(fields, "index")
    if index < 0 or index >= len(items):
        raise ValueError(which + " 里有 " + str(len(items)) + " 项，index 要落在这个范围内。")
    item = items[index]
    if subject != "ExtrusionEntity" and type(item).__name__ != subject:
        raise ValueError("第 " + str(index) + " 项是 " + type(item).__name__ + "，不是 " + subject + "。")
    return item


def _preset_collection(fields):
    name = _pick_text(fields, "collection", "prints")
    if name not in _COLLECTIONS:
        raise ValueError("collection 要是 prints、printers、filaments、sla_prints、sla_materials 之一。")
    return getattr(orca.host.preset_bundle(), name)


def _demo_window():
    return _session.get("demo")


def _window_is_open():
    window = _demo_window()
    if window is None:
        return False
    try:
        return bool(window.is_open())
    except Exception:
        return False


def _describe(value, depth=0):
    if value is None:
        return "已调用，没有返回值。"
    if isinstance(value, bool):
        return "true" if value else "false"
    if isinstance(value, (int, float)) and not isinstance(value, bool):
        return str(value)
    if isinstance(value, str):
        return repr(value)
    if isinstance(value, dict):
        lines = []
        for key, item in value.items():
            lines.append(str(key) + ": " + _describe(item, depth + 1))
        return "\n".join(lines) or "{}"
    if isinstance(value, (list, tuple)):
        if len(value) == 0:
            return "空列表"
        lines = ["共 " + str(len(value)) + " 项"]
        for index, item in enumerate(value):
            if index >= 12:
                lines.append("… 其余 " + str(len(value) - index) + " 项省略")
                break
            lines.append(str(index) + ". " + _describe(item, depth + 1))
        return "\n".join(lines)
    name = type(value).__name__
    try:
        if name == "UiWindow":
            state = "开着" if value.is_open() else "已关闭"
            return "窗口 #" + str(value.id) + "，" + state
        if name == "Layer":
            return "层，层高 " + str(value.height) + " mm，打印高度 " + str(value.print_z) + " mm，岛 " + str(value.island_count) + " 个"
        if name == "Point":
            return "(" + str(value.x) + ", " + str(value.y) + ")"
        if name == "Polygon":
            return "多边形，" + str(value.size()) + " 个点"
        if name == "ExPolygon":
            return "带孔形状，面积 " + str(value.area())
        if name == "BoundingBox":
            return "包围盒 min " + _describe(value.min) + "，max " + _describe(value.max)
        if name == "PrintObject":
            return "打印对象 #" + str(value.id()) + "，" + str(len(value.layers())) + " 层"
        if name == "Print":
            return "当前打印，" + str(len(value.objects())) + " 个对象"
        if name == "Surface":
            return "表面，面积 " + str(value.area())
        if name == "ModelObject":
            return "模型「" + str(value.name) + "」#" + str(value.id())
        if name == "ModelVolume":
            return "部件「" + str(value.name) + "」#" + str(value.id())
        if name == "ModelInstance":
            return "副本 #" + str(value.id())
        if name == "Model":
            return "模型，" + str(value.object_count()) + " 个图形"
        if name == "Preset":
            return "预设 " + str(value.name)
        if name == "PresetCollection":
            return "预设集合，" + str(value.size()) + " 个，当前 " + str(value.get_selected_preset_name())
        if name == "PresetBundle":
            return "预设包"
        if name == "Plater":
            return "盘面"
        if name == "ProgressDialog":
            return "进度框 #" + str(value.id) + ("，开着" if value.is_open() else "，已关闭")
        if name == "ExtrusionPath":
            return "路径，宽 " + str(value.width) + "，高 " + str(value.height) + "，" + str(len(value.points())) + " 个点"
        if name == "ExtrusionEntityCollection":
            return "挤出集合，" + str(value.size()) + " 项"
        if name == "LayerRegion":
            return "层区域"
        if name == "PrintRegion":
            return "打印区域"
    except Exception:
        pass
    text = repr(value)
    if "object at 0x" in text:
        return name
    return text


def _show(value, printed):
    text = printed
    if value is not None or not printed:
        text += _describe(value)
    return text


def _points_source(value):
    rows = ", ".join("[" + str(int(point[0])) + ", " + str(int(point[1])) + "]" for point in value)
    return "np.asarray([" + rows + "], dtype=np.int64)"


def _arg_source(field, script):
    """Python text for one argument, plus the value the call actually receives."""
    name = str(field.get("name") or "value")
    shape = field.get("shape") or ""
    raw = str(field.get("value") or "").strip()
    value = _parse_literal(raw, name)
    if shape == "point":
        return "orca.host.Point(" + str(int(value[0])) + ", " + str(int(value[1])) + ")", _as_point(value, name)
    if shape == "points":
        made = _materialize(value, shape, name)
        return _points_source(value), made
    if shape == "polygon":
        polygon = _as_polygon(value, name)
        script.append("polygon = orca.host.Polygon()")
        script.append("polygon.set_points(" + _points_source(value) + ")")
        return "polygon", polygon
    if shape == "expolygon":
        shape_value = _as_expolygon(value, name)
        script.append("contour = orca.host.Polygon()")
        script.append("contour.set_points(" + _points_source(value) + ")")
        script.append("shape = orca.host.ExPolygon(contour, None)")
        return "shape", shape_value
    if shape == "polygons":
        made = _materialize(value, shape, name)
        if made is None:
            return "None", None
        script.append("polygons = []")
        for ring in value:
            script.append("ring = orca.host.Polygon()")
            script.append("ring.set_points(" + _points_source(ring) + ")")
            script.append("polygons.append(ring)")
        return "polygons", made
    if shape == "expolygons":
        made = _materialize(value, shape, name)
        script.append("shapes = []")
        for ring in value:
            script.append("ring = orca.host.Polygon()")
            script.append("ring.set_points(" + _points_source(ring) + ")")
            script.append("shapes.append(orca.host.ExPolygon(ring, None))")
        return "shapes", made
    if name == "surface_type" and isinstance(value, str):
        return "orca.host.SurfaceType." + value, _materialize(value, shape, name)
    return raw, _materialize(value, shape, name)


def _call_sources(fields, script):
    sources = []
    values = []
    for field in fields:
        source, value = _arg_source(field, script)
        sources.append(source)
        values.append(value)
    return sources, values


def _note_object(script):
    obj, _ = _locked_model_object()
    script.append("obj = next(item for item in orca.host.model().objects() if item.id() == " + str(int(obj.id())) + ")")
    return obj


def _run(path, fields):
    """Run one browser call. Returns the Python that ran, then the result text."""
    script = []
    try:
        parent_path, _, name = path.rpartition(".")
        parent = _resolve(parent_path) if parent_path else orca
        target = getattr(parent, name)
        kind = _kind(target, inspect.isclass(parent))
        if kind == "module":
            raise ValueError("Select a function, method or value.")
        supplied = fields if isinstance(fields, list) else []
        receiver_fields = [field for field in supplied if field.get("group") and field.get("role") != "pick"]
        argument_fields = [field for field in supplied if not field.get("group") and field.get("role") != "pick"]
        subject = parent.__name__ if inspect.isclass(parent) else ""

        def receiver():
            if subject == "Print":
                script.append("plate = orca.host.ui.current_print()")
                plate = orca.host.ui.current_print()
                if plate is None:
                    raise ValueError("没有打开的盘子。")
                return "plate", plate
            if subject == "Model":
                script.append("model = orca.host.model()")
                return "model", orca.host.model()
            if subject == "Plater":
                script.append("plater = orca.host.plater()")
                return "plater", orca.host.plater()
            if subject == "PresetBundle":
                script.append("bundle = orca.host.preset_bundle()")
                return "bundle", orca.host.preset_bundle()
            if subject == "PresetCollection":
                collection_name = _pick_text(supplied, "collection", "prints")
                script.append("collection = orca.host.preset_bundle()." + collection_name)
                return "collection", _preset_collection(supplied)
            if subject == "Preset":
                collection_name = _pick_text(supplied, "collection", "prints")
                script.append("preset = orca.host.preset_bundle()." + collection_name + ".get_selected_preset()")
                return "preset", _preset_collection(supplied).get_selected_preset()
            if subject == "UiWindow":
                script.append("# 先调用 host.ui.create_window，下面用它返回的窗口")
                window = _demo_window()
                if window is None:
                    raise ValueError("先调用 host.ui.create_window 打开一个窗口。")
                if name in ("post", "close") and not window.is_open():
                    raise ValueError("这个窗口已经关了。再调用一次 create_window。")
                return "window", window
            if subject == "ProgressDialog":
                script.append("# 先调用 host.ui.create_progress_dialog，下面用它返回的进度框")
                dialog = _session.get("progress")
                if dialog is None or not dialog.is_open():
                    raise ValueError("先调用 host.ui.create_progress_dialog 打开一个进度框。")
                return "dialog", dialog
            if subject == "ModelObject":
                return "obj", _note_object(script)
            if subject == "ModelVolume":
                obj = _note_object(script)
                index = _pick_int(supplied, "volume")
                script.append("volume = obj.volumes()[" + str(index) + "]")
                volumes = obj.volumes()
                if index < 0 or index >= len(volumes):
                    raise ValueError("这个图形有 " + str(len(volumes)) + " 个部件，volume 要落在这个范围内。")
                return "volume", volumes[index]
            if subject == "ModelInstance":
                obj = _note_object(script)
                index = _pick_int(supplied, "instance")
                script.append("instance = obj.instances()[" + str(index) + "]")
                instances = obj.instances()
                if index < 0 or index >= len(instances):
                    raise ValueError("这个图形有 " + str(len(instances)) + " 个副本，instance 要落在这个范围内。")
                return "instance", instances[index]
            if subject == "BoundingBox":
                obj = _note_object(script)
                script.append("box = obj.bounding_box()")
                return "box", obj.bounding_box()
            if subject == "TriangleMesh":
                obj = _note_object(script)
                index = _pick_int(supplied, "volume")
                script.append("mesh = obj.volumes()[" + str(index) + "].mesh()")
                volumes = obj.volumes()
                if index < 0 or index >= len(volumes):
                    raise ValueError("这个图形有 " + str(len(volumes)) + " 个部件，volume 要落在这个范围内。")
                return "mesh", volumes[index].mesh()
            if subject in _PRINT_GRAPH:
                _note_object(script)
                script.append("printed = orca.host.ui.selected_print_object()")
                printed = orca.host.ui.selected_print_object()
                if printed is None:
                    raise ValueError("这个图形还没有进入当前打印。先切片。")
                if subject == "PrintObject":
                    return "printed", printed
                layer_index = _pick_int(supplied, "layer")
                script.append("layer = printed.layers()[" + str(layer_index) + "]")
                layers = printed.layers()
                if layer_index < 0 or layer_index >= len(layers):
                    raise ValueError("这个图形有 " + str(len(layers)) + " 层，layer 要落在这个范围内。")
                layer = layers[layer_index]
                if subject == "Layer":
                    return "layer", layer
                region_index = _pick_int(supplied, "region")
                script.append("region = layer.regions()[" + str(region_index) + "]")
                regions = layer.regions()
                if region_index < 0 or region_index >= len(regions):
                    raise ValueError("这一层有 " + str(len(regions)) + " 个区域，region 要落在这个范围内。")
                region = regions[region_index]
                if subject == "LayerRegion":
                    return "region", region
                if subject == "PrintRegion":
                    script.append("print_region = region.region()")
                    return "print_region", region.region()
                if subject == "SurfaceCollection":
                    script.append("slices = region.slices")
                    return "slices", region.slices
                which = _pick_text(supplied, "which", "perimeters")
                script.append("group = region." + which)
                if which == "perimeters":
                    group = region.perimeters
                elif which == "fills":
                    group = region.fills
                else:
                    raise ValueError("which 要是 perimeters 或 fills。")
                if subject == "ExtrusionEntityCollection":
                    return "group", group
                index = _pick_int(supplied, "index")
                if subject == "ExtrusionPath":
                    script.append("item = group.flatten_paths()[" + str(index) + "]")
                    items = group.flatten_paths()
                else:
                    script.append("item = group.entities[" + str(index) + "]")
                    items = group.entities
                if index < 0 or index >= len(items):
                    raise ValueError("这一组有 " + str(len(items)) + " 项，index 要落在这个范围内。")
                return "item", items[index]
            if not inspect.isclass(parent):
                raise ValueError(name + " is not called on an object.")
            sources, values = _call_sources(receiver_fields, script)
            if not sources:
                example = _class_example(parent)
                if example:
                    values = list(_literal_args(example))
                    sources = [repr(item) for item in values]
            script.append("receiver = orca." + parent_path + "(" + ", ".join(sources) + ")")
            return "receiver", parent(*values)

        holder = None
        call_values = None
        if kind == "class":
            sources, call_values = _call_sources(receiver_fields or argument_fields, script)
            script.append("orca." + path + "(" + ", ".join(sources) + ")")
        elif kind in ("property", "method"):
            holder_name, holder = receiver()
            if kind == "property":
                script.append(holder_name + "." + name)
            else:
                sources, call_values = _call_sources(argument_fields, script)
                script.append(holder_name + "." + name + "(" + ", ".join(sources) + ")")
        elif kind == "function":
            sources, call_values = _call_sources(argument_fields, script)
            script.append("orca." + path + "(" + ", ".join(sources) + ")")
        else:
            script.append("orca." + path)

        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            if kind == "class":
                value = target(*(call_values or []))
            elif kind == "property":
                value = getattr(holder, name)
            elif kind == "method":
                value = getattr(holder, name)(*(call_values or []))
            elif kind == "function":
                value = target(*(call_values or []))
            else:
                value = target
        if type(value).__name__ == "UiWindow":
            _session["demo"] = value
        if type(value).__name__ == "ProgressDialog":
            _session["progress"] = value
        return "\n".join(script), _show(value, buf.getvalue())
    except ValueError as exc:
        return "\n".join(script), str(exc)
    except Exception:
        return "\n".join(script), traceback.format_exc()


class Browser(orca.script.ScriptPluginCapabilityBase):
    def __init__(self):
        super().__init__()
        self._window = None

    def get_name(self):
        return "browse"

    def execute(self):
        root = Path(__file__).resolve().parent
        html = (root / "index.html").read_text(encoding="utf-8")
        vue = (root / "vue.global.prod.js").read_text(encoding="utf-8").replace("</script>", "<\\/script>")
        html = html.replace('<script src="vue.global.prod.js"></script>', "<script>\n" + vue + "\n</script>", 1)
        self._window = orca.host.ui.create_window(
            html, "orca.host", 1100, 720, self._on_message, self._on_close)
        return orca.ExecutionResult.success()

    def _on_message(self, data):
        if not isinstance(data, dict) or self._window is None or not self._window.is_open():
            return
        kind = data.get("type")
        if kind == "ready":
            seen = set()
            tree = _walk(orca.host, "host", "host", False, seen)
            self._window.post({"type": "tree", "nodes": [tree]})
            return
        if kind == "selection":
            self._post_plate()
            return
        if kind == "lock":
            orca.host.ui.lock_object(int(data.get("id") or 0))
            self._post_plate()
            return
        if kind != "run":
            return
        node_id = data.get("id")
        if not isinstance(node_id, str) or not node_id.startswith("host"):
            return
        code, text = _run(node_id, data.get("args"))
        if self._window.is_open():
            self._window.post({"type": "result", "id": node_id, "code": code, "text": text})

    def _post_plate(self):
        objects = []
        for item in orca.host.ui.plate_objects():
            objects.append({
                "id": int(item.get("id") or 0),
                "name": str(item.get("name") or ""),
                "layers": int(item.get("layers") or 0),
                "ready": bool(item.get("ready")),
            })
        locked = orca.host.ui.locked_object()
        self._window.post({
            "type": "selection",
            "objects": objects,
            "locked": int(locked.get("id") or 0),
            "busy": bool(locked.get("busy")),
            "window_open": _window_is_open(),
        })

    def _on_close(self):
        self._window = None


@orca.plugin
class HostApiBrowser(orca.base):
    def register_capabilities(self):
        orca.register_capability(Browser)
