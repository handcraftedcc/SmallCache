"""Exercise the SmallCache Geo SOPs with Houdini 22 hython."""

import argparse
import math
from pathlib import Path
import random
import struct

import hou

from houdini_background import wait_for
from houdini_roundtrip import set_range


def point_cloud(count, special_values=False):
    geometry = hou.Geometry()
    rng = random.Random(27)
    geometry.createPoints([
        (i * 0.0023 + rng.random() * 0.2, -3.5 + rng.random(), rng.random() * 5)
        for i in range(count)
    ])
    geometry.addAttrib(hou.attribType.Point, "id", -1)
    geometry.setPointIntAttribValues("id", [70000 - i * 3 for i in range(count)])
    geometry.addAttrib(hou.attribType.Point, "v", (8.5, -3.0, 4.0))
    geometry.setPointFloatAttribValues("v", [rng.uniform(-50, 20) for _ in range(count * 3)])
    geometry.addAttrib(hou.attribType.Point, "label", "water")
    geometry.setPointStringAttribValues("label", ["water", "spray"] * (count // 2) + ["water"] * (count % 2))
    geometry.addAttrib(hou.attribType.Point, "signed", 0.0)
    geometry.setPointFloatAttribValues("signed", [-3.5] * count)
    if special_values:
        data = struct.pack("<4I", 0x80000000, 0x7FC01234, 0x7F800000, 0xFF800000)
        data += struct.pack("<f", -3.5) * (count - 4)
        geometry.setPointFloatAttribValuesFromString("signed", data, hou.numericData.Float32)
    group = geometry.createPointGroup("particles", is_ordered=True)
    group.add((geometry.point(9), geometry.point(2), geometry.point(15)))
    return geometry


def mesh(size):
    geometry = hou.Geometry()
    points = geometry.createPoints([
        (x * 0.032, math.sin(x * 0.32) * math.cos(y * 0.31), y * 0.023)
        for y in range(size) for x in range(size)
    ])
    material = geometry.addAttrib(hou.attribType.Prim, "name", "water")
    foam = geometry.addAttrib(hou.attribType.Prim, "foam", 0.75)
    uv = geometry.addAttrib(hou.attribType.Vertex, "uv", (0.25, 0.5, 0.75))
    geometry.addAttrib(hou.attribType.Global, "time_window", (0.0, -4.0, 9.0, 1.0, 5.0))
    geometry.setGlobalAttribValue("time_window", (0.5, -3.0, 8.0, 4.0, 6.0))
    geometry.addArrayAttrib(hou.attribType.Global, "samples", hou.attribData.Float)
    geometry.setGlobalAttribValue("samples", (-2.0, 3.25, 27.5))
    geometry.addAttrib(hou.attribType.Global, "tags", {"medium": "water"})
    selection = geometry.createPrimGroup("surface")
    for y in range(size - 1):
        for x in range(size - 1):
            base = y * size + x
            face = geometry.createPolygon()
            face.setAttribValue(foam, math.sin(x * 0.17 + y * 0.23))
            if (x + y) % 3 == 0:
                face.setAttribValue(material, "spray")
                selection.add(face)
            for j, index in enumerate((base, base + 1, base + size + 1, base + size)):
                vertex = face.addVertex(points[index])
                vertex.setAttribValue(uv, (j / 3, x * 0.0003, y * 0.0006))
    curve = geometry.createPolygon(is_closed=False)
    for index in (5, 2, 1, 2):
        curve.addVertex(points[index])
    return geometry


def interleaved_vertices():
    geometry = hou.Geometry()
    points = geometry.createPoints([(2, 1, 1), (1, 2, 3), (7, 3, 1), (3, 2, 1)])
    first, second = geometry.createPolygon(), geometry.createPolygon()
    value = geometry.addAttrib(hou.attribType.Vertex, "corner", 0.5)
    for i, point in enumerate(points[:3]):
        first.addVertex(point).setAttribValue(value, i * 2.0)
        second.addVertex(points[i + 1]).setAttribValue(value, i * 2.0 + 1)
    return geometry


def assert_structure(expected, actual):
    assert len(expected.points()) == len(actual.points())
    topology = lambda geo: [
        (p.type(), p.isClosed(), tuple((v.linearNumber(), v.point().number()) for v in p.vertices()))
        for p in geo.prims()
    ]
    assert topology(expected) == topology(actual)
    for groups, number in (("pointGroups", "points"), ("primGroups", "prims")):
        memberships = lambda geo: {
            group.name(): tuple(item.number() for item in getattr(group, number)())
            for group in getattr(geo, groups)()
        }
        assert memberships(expected) == memberships(actual)
    for owner in ("pointAttribs", "vertexAttribs", "primAttribs", "globalAttribs"):
        schema = lambda geo: {
            a.name(): (a.dataType(), a.size(), a.defaultValue(), a.isArrayType())
            for a in getattr(geo, owner)()
        }
        assert schema(expected) == schema(actual)


def cooked(node):
    node.cook(force=True)
    assert not node.errors(), node.errors()
    return node.geometry().freeze()


def set_path(node, path):
    node.parm("file").set(path.as_posix())


GEO_PRESETS = {
    "lossless": (0.0, 0.0),
    "high": (0.0001, 0.0001),
    "balanced": (0.001, 0.001),
    "compact": (0.005, 0.005),
    "preview": (0.02, 0.01),
    "draft": (0.1, 0.05),
}


def set_preset(node, name):
    """Choose a compression preset the way the UI does, so its callback fills in the settings."""
    node.parm("preset").set(name)
    node.parm("preset").pressButton()


def save(node, frames=1):
    node.parm("save").pressButton()
    expected = f"Saved {frames} frame" + ("s" if frames != 1 else "")
    assert node.parm("status").eval() == expected, node.parm("status").eval()


def stash(obj, geometry, name):
    node = obj.createNode("stash", name)
    node.parm("stash").set(geometry)
    return node


def attribute_rule(node, index, owner, pattern, accuracy, tolerance=0):
    node.parm(f"attributeowner{index}").set(owner)
    node.parm(f"attributematch{index}").set(pattern)
    node.parm(f"attributeencoding{index}").set(accuracy)
    if accuracy != "exact":
        node.parm(f"attribute{accuracy}{index}").set(tolerance)


def check_lossy_overrides(obj, writer, reader, source, output):
    geometry = hou.Geometry()
    geometry.merge(cooked(source))
    count = len(geometry.points())
    geometry.addAttrib(hou.attribType.Point, "foam", 0.0)
    geometry.setPointFloatAttribValues("foam", [0.0] + [
        (1.3 + math.sin(i * 0.019)) * (1 if i % 2 == 0 else -1) for i in range(1, count)
    ])
    geometry.addAttrib(hou.attribType.Point, "id", 0.0)
    geometry.setPointFloatAttribValues("id", [0.123456 * i for i in range(count)])
    source = stash(obj, geometry, "attribute_overrides_source")
    writer.setInput(0, source)
    path = output / "attribute-overrides.smallgeo"
    set_path(writer, path)
    set_path(reader, path)
    assert writer.parm("attributepattern").eval() == "Cd N uv rest v"
    presets = [item for item in writer.parm("preset").menuItems() if item != "custom"]
    assert presets == list(GEO_PRESETS), presets
    for name, (position_error, attribute_error) in GEO_PRESETS.items():
        set_preset(writer, name)
        assert writer.parm("preset").evalAsString() == name
        assert abs(writer.parm("positionerror").eval() - position_error) < 1e-12, name
        assert abs(writer.parm("attributeerror").eval() - attribute_error) < 1e-12, name
        assert writer.parm("secondary").evalAsString() == "zstd", name
    set_preset(writer, "balanced")
    writer.parm("positionerror").set(0)
    writer.parm("positionerror").pressButton()
    assert writer.parm("preset").evalAsString() == "custom"
    writer.parm("attributepattern").set("foam uv")
    writer.parm("attributeoverrides").set(4)
    attribute_rule(writer, 1, "point", "foam", "relative", 1.25)
    attribute_rule(writer, 2, "primitive", "foam", "absolute", 0.006)
    attribute_rule(writer, 3, "vertex", "uv", "exact")
    attribute_rule(writer, 4, "any", "*", "absolute", 0.02)
    writer.updateParmStates()
    assert not writer.parm("positionerror").isHidden()
    assert not writer.parm("attributerelative1").isHidden()
    assert writer.parm("attributeabsolute1").isHidden()
    assert not writer.parm("attributeabsolute2").isHidden()
    assert writer.parm("attributeabsolute3").isHidden()
    save(writer)
    expected, actual = cooked(source), cooked(reader)
    assert_structure(expected, actual)
    assert expected.pointFloatAttribValuesAsString("P") == actual.pointFloatAttribValuesAsString("P")
    assert expected.pointFloatAttribValuesAsString("id") == actual.pointFloatAttribValuesAsString("id")
    assert expected.vertexFloatAttribValues("uv") == actual.vertexFloatAttribValues("uv")
    relative = 0.0
    for before, after in zip(expected.pointFloatAttribValues("foam"), actual.pointFloatAttribValues("foam")):
        if before == 0:
            assert after == 0
        else:
            relative = max(relative, abs(after - before) / abs(before))
    absolute = max(abs(before - after) for before, after in zip(
        expected.primFloatAttribValues("foam"), actual.primFloatAttribValues("foam")
    ))
    assert 0 < relative <= 0.0125, relative
    assert 0 < absolute <= 0.006, absolute
    print(f"Owner-scoped overrides: point error {relative:.4%}, primitive error {absolute:.7g}")

    set_preset(writer, "lossless")
    writer.parm("attributeoverrides").set(0)
    writer.parm("attributepattern").set("")
    writer.updateParmStates()
    assert not writer.parm("positionerror").isHidden()
    assert writer.parm("positionerror").eval() == 0 and writer.parm("attributeerror").eval() == 0
    assert not writer.parm("zstdlevel").isHidden()
    writer.parm("secondary").set("lz4")
    writer.updateParmStates()
    assert writer.parm("zstdlevel").isHidden()
    set_preset(writer, "lossless")
    save(writer)
    reader.parm("reload").pressButton()
    actual = cooked(reader)
    assert expected.pointFloatAttribValues("foam") == actual.pointFloatAttribValues("foam")
    assert expected.primFloatAttribValues("foam") == actual.primFloatAttribValues("foam")


def predictive_sources(obj, surface):
    mixed = hou.Geometry()
    mixed.merge(cooked(surface))
    for indices in ((0, 1, 98), (1, 2, 3, 4, 103)):
        primitive = mixed.createPolygon()
        for i in indices:
            primitive.addVertex(mixed.point(i))
    uv = mixed.findVertexAttrib("uv")
    for primitive in mixed.prims():
        for vertex in primitive.vertices():
            x, _, z = vertex.point().position()
            vertex.setAttribValue(uv, (x / 5, z / 5, 0.0))
    mixed.prim(1).vertices()[0].setAttribValue(uv, (0.75, -0.5, 0.0))
    # Exercise exact point attributes when the point-order optimizer permutes P internally.
    cloud = hou.Geometry()
    order = list(range(32768))
    random.Random(12).shuffle(order)
    cloud.createPoints([
        ((i % 128) * 0.82137 + 0.0017, ((i // 128) % 32) * 2.5511, (i // 4096) * 5.3677)
        for i in order
    ])
    cloud.addAttrib(hou.attribType.Point, "id", -1)
    cloud.setPointIntAttribValues("id", order)
    cloud.addAttrib(hou.attribType.Point, "label", "")
    cloud.setPointStringAttribValues("label", ["even" if i % 2 == 0 else "odd" for i in order])
    return stash(obj, mixed, "predictive_polys"), stash(obj, cloud, "predictive_points")


def predictive_chunk_kinds(data):
    count, directory = struct.unpack_from("<IQ", data, 12)
    for _ in range(count):
        start, end, role, name_length = struct.unpack_from("<QQBH", data, directory)
        directory += 19 + name_length
        if role == 6:
            kinds = set()
            while start < end:
                kind, _, _, _, _, stored_size, _ = struct.unpack_from("<BBHIIII", data, start)
                kinds.add(kind)
                start += 20 + stored_size
            return kinds
    return set()


def check_predictive_cache(obj, cache, surface, interleaved, output):
    mixed, cloud = predictive_sources(obj, surface)
    cache.parm("predictive").set(1)
    set_preset(cache, "compact")
    cache.parm("attributeoverrides").set(1)
    attribute_rule(cache, 1, "vertex", "uv", "absolute", 0.001)
    for name, source in (("mixed", mixed), ("pointcloud", cloud), ("interleaved", interleaved)):
        cache.parm("loadfromdisk").set(0)
        cache.setInput(0, source)
        path = output / f"predictive-{name}.smallgeo"
        set_path(cache, path)
        expected = cooked(source)
        save(cache)
        assert cache.parm("loadfromdisk").eval()
        data = path.read_bytes()
        assert struct.unpack_from("<4sHH", data) == (b"SCGE", 1, 0)
        actual = cooked(cache)
        assert_structure(expected, actual)
        left, right = expected.pointFloatAttribValues("P"), actual.pointFloatAttribValues("P")
        error = max(math.dist(left[i:i+3], right[i:i+3]) for i in range(0, len(left), 3))
        assert error <= 0.005000001
        if name == "mixed":
            assert {10, 11, 12} <= predictive_chunk_kinds(data)
            assert predictive_chunk_kinds(data) & {13, 15}
            assert 0 < error
            a, b = expected.vertexFloatAttribValues("uv"), actual.vertexFloatAttribValues("uv")
            assert 0 < max(abs(x - y) for x, y in zip(a, b)) <= 0.001
            assert expected.primStringAttribValues("name") == actual.primStringAttribValues("name")
            assert expected.vertexFloatAttribValues("uv") == cooked(source).vertexFloatAttribValues("uv")
        elif name == "pointcloud":
            assert {8, 9} <= predictive_chunk_kinds(data)
            assert 0 < error
            assert expected.pointIntAttribValues("id") == actual.pointIntAttribValues("id")
            assert expected.pointStringAttribValues("label") == actual.pointStringAttribValues("label")
        else:
            assert expected.vertexFloatAttribValues("corner") == actual.vertexFloatAttribValues("corner")

    # A disabled predictive setting can still play a frame that describes its own layout.
    cache.parm("predictive").set(0)
    assert_structure(expected, cooked(cache))
    cache.parm("loadfromdisk").set(0)
    cache.parm("attributeoverrides").set(0)


def topology_sources():
    """Polygon meshes that stress the adjacency connectivity coder and parallelogram prediction."""
    rng = random.Random(5)
    n = 24

    def lattice(shuffle=None, extra=0):
        geometry = hou.Geometry()
        coordinates = [(x * 0.1 + rng.random() * 0.03, rng.random() * 0.2, y * 0.1 + rng.random() * 0.03)
                       for y in range(n) for x in range(n)]
        if shuffle:
            coordinates = [coordinates[i] for i in shuffle]
        coordinates += [(rng.random(), rng.random(), rng.random()) for _ in range(extra)]
        return geometry, geometry.createPoints(coordinates)

    def polygon(geometry, points, indices, closed=True):
        face = geometry.createPolygon(is_closed=closed)
        for i in indices:
            face.addVertex(points[i])

    sources = {}
    geometry, points = lattice()
    for y in range(n - 1):
        for x in range(n - 1):
            b = y * n + x
            polygon(geometry, points, (b, b + 1, b + n + 1))
            polygon(geometry, points, (b, b + n + 1, b + n))
    sources["triangles"] = geometry

    geometry, points = lattice()
    for y in range(n - 1):
        for x in range(n - 1):
            b = y * n + x
            r = rng.random()
            if r < 0.3:
                polygon(geometry, points, (b, b + 1, b + n + 1, b + n))
            elif r < 0.6:
                polygon(geometry, points, (b, b + 1, b + n + 1))
                polygon(geometry, points, (b, b + n + 1, b + n))
            elif r < 0.8 and x < n - 2:
                polygon(geometry, points, (b, b + 1, b + 2, b + n + 2, b + n + 1, b + n))
            else:
                polygon(geometry, points, (b + n, b, b + 1, b + n + 1), closed=(x + y) % 2 == 0)
    sources["mixed_open"] = geometry

    order = list(range(n * n))
    rng.shuffle(order)
    inverse = [0] * len(order)
    for i, p in enumerate(order):
        inverse[p] = i
    geometry, points = lattice(shuffle=order, extra=64)
    quads = [(y * n + x, y * n + x + 1, y * n + x + n + 1, y * n + x + n)
             for y in range(n - 1) for x in range(n - 1)]
    rng.shuffle(quads)
    for quad in quads:
        polygon(geometry, points, [inverse[i] for i in quad])
    sources["shuffled_unreferenced"] = geometry

    geometry = hou.Geometry()
    points = geometry.createPoints([(rng.random(), rng.random(), rng.random()) for _ in range(12)])
    for indices in ((0, 1, 2), (1, 0, 3), (1, 0, 4), (0, 1, 5), (0, 1, 2), (2, 1, 0), (6,), (6, 7), (7, 6),
                    (8, 8, 9, 9), (8, 9, 10, 8, 9, 10, 11), (3, 3, 3)):
        polygon(geometry, points, indices)
    sources["non_manifold"] = geometry

    geometry = hou.Geometry()
    points = geometry.createPoints([(rng.random(), rng.random(), rng.random()) for _ in range(2000)])
    for _ in range(6000):
        polygon(geometry, points, [rng.randrange(2000) for _ in range(rng.choice((3, 4, 4, 5, 7)))])
    sources["soup"] = geometry
    return sources


def check_predictive_topology(obj, cache, output):
    """Geo 1.2 predictive connectivity and positions restore exact numbering and corner order."""
    cache.parm("predictive").set(1)
    set_preset(cache, "compact")
    for name, geometry in topology_sources().items():
        cache.parm("loadfromdisk").set(0)
        source = stash(obj, geometry, f"topology_{name}")
        cache.setInput(0, source)
        path = output / f"topology-{name}.smallgeo"
        set_path(cache, path)
        expected = cooked(source)
        save(cache)
        data = path.read_bytes()
        assert struct.unpack_from("<4sHH", data) == (b"SCGE", 1, 0)
        kinds = predictive_chunk_kinds(data)
        assert kinds & {13, 15} and not kinds & {7}, (name, kinds)
        actual = cooked(cache)
        assert_structure(expected, actual)
        left, right = expected.pointFloatAttribValues("P"), actual.pointFloatAttribValues("P")
        assert max(math.dist(left[i:i + 3], right[i:i + 3]) for i in range(0, len(left), 3)) <= 0.005000001
        print(f"Topology {name}: {path.stat().st_size} bytes, chunk kinds {sorted(kinds)}")
    cache.parm("loadfromdisk").set(0)


def numeric_storage_geometry(obj):
    """Points, quads and detail data with float16 and 8/16/32/64-bit integer attributes."""
    rng = random.Random(11)
    count = 3000
    geometry = hou.Geometry()
    points = geometry.createPoints([(i * 0.01, rng.random(), -rng.random()) for i in range(count)])
    quads = []
    for i in range(0, count - 4, 4):
        face = geometry.createPolygon()
        quads.append(face)
        for j in range(4):
            face.addVertex(points[i + j])
    specials = [0.0, -0.0, math.inf, -math.inf, math.nan, 65504.0, -65504.0, 6.0e-8, 1.0e-4, 0.5]
    values = specials + [math.sin(i * 0.01) * 12.5 for i in range(count - len(specials))]
    smooth = [math.sin(i * 0.002 + c) * 7.0 for i in range(count) for c in range(3)]
    spec = {
        "h3": (3, smooth, hou.attribType.Point),
        "hs": (1, values, hou.attribType.Point),
        "hconst": (1, [0.75] * count, hou.attribType.Point),
    }
    for name, (size, data, owner) in spec.items():
        geometry.addAttrib(owner, name, tuple([0.0] * size) if size > 1 else 0.0)
        geometry.setPointFloatAttribValues(name, data)
    ints = {
        "i8": (1, [rng.randint(-128, 127) for _ in range(count)]),
        "u8": (1, [rng.randint(0, 255) for _ in range(count)]),
        "i16": (2, [rng.randint(-32768, 32767) for _ in range(2 * count)]),
        "i32": (1, [rng.randint(-2**31, 2**31 - 1) for _ in range(count)] ),
        "i64": (1, [rng.choice((-2**63, 2**63 - 1, 0, -1, 1, rng.randint(-2**62, 2**62))) for _ in range(count)]),
        "ids": (1, list(range(count))),
        "shuffled": (1, rng.sample(range(100000, 100000 + count), count)),
        "const": (1, [123456] * count),
    }
    precision = {"i8": "int8", "u8": "uint8", "i16": "int16", "i32": "int32", "i64": "int64",
                 "ids": "int32", "shuffled": "int32", "const": "int32"}
    for name, (size, data) in ints.items():
        geometry.addAttrib(hou.attribType.Point, name, tuple([0] * size) if size > 1 else 0)
        geometry.setPointIntAttribValues(name, data)
    geometry.addAttrib(hou.attribType.Prim, "pf", 0.0)
    geometry.setPrimFloatAttribValues("pf", [i * 0.37 - 100 for i in range(len(quads))])
    geometry.addAttrib(hou.attribType.Prim, "pi", 0)
    geometry.setPrimIntAttribValues("pi", [rng.randint(-5000, 5000) for _ in quads])
    geometry.addAttrib(hou.attribType.Vertex, "vi", 0)
    geometry.setVertexIntAttribValues("vi", [(i // 4) * 7 + i % 4 for i in range(4 * len(quads))])
    geometry.addAttrib(hou.attribType.Global, "dh", (0.0, 0.0, 0.0))
    geometry.setGlobalAttribValue("dh", (0.5, -2.25, 100.0))
    geometry.addAttrib(hou.attribType.Global, "di", 0)
    geometry.setGlobalAttribValue("di", -42)
    cast = obj.createNode("attribcast")
    cast.setInput(0, stash(obj, geometry, "numeric_storage_source"))
    casts = [("point", "h3 hs hconst", "fpreal16"), ("primitive", "pf", "fpreal16"),
             ("detail", "dh", "fpreal16"), ("vertex", "vi", "int16"), ("primitive", "pi", "int16"),
             ("detail", "di", "int64")] + [("point", n, p) for n, p in precision.items()]
    cast.parm("numcasts").set(len(casts))
    for i, (owner, names, prec) in enumerate(casts, 1):
        cast.parm(f"class{i}").set(owner)
        cast.parm(f"attribs{i}").set(names)
        cast.parm(f"precision{i}").set(prec)
    return cooked(cast)


def check_numeric_attributes(source, roundtrip):
    """roundtrip(geometry, tolerance) must return the geometry restored from a SmallCache Geo frame.

    tolerance None means lossless; otherwise every float attribute is lossy at that absolute error."""
    exact = roundtrip(source, None)
    assert_structure(source, exact)
    for owner in ("point", "prim", "vertex", "global"):
        for attribute in getattr(source, owner + "Attribs")():
            name = attribute.name()
            if attribute.dataType() == hou.attribData.Float and owner != "global":
                kind = {"point": "point", "prim": "prim", "vertex": "vertex"}[owner]
                fetch = f"{kind}FloatAttribValuesAsString"
                assert getattr(source, fetch)(name) == getattr(exact, fetch)(name), (owner, name)
            elif attribute.dataType() == hou.attribData.Int and owner != "global":
                fetch = f"{owner}IntAttribValues"
                assert getattr(source, fetch)(name) == getattr(exact, fetch)(name), (owner, name)
    for name in ("dh", "di"):
        assert source.attribValue(name) == exact.attribValue(name)
    tolerance = 0.005
    lossy = roundtrip(source, tolerance)
    assert_structure(source, lossy)
    for name in ("h3", "hconst"):
        before, after = source.pointFloatAttribValues(name), lossy.pointFloatAttribValues(name)
        assert max(abs(a - b) for a, b in zip(before, after)) <= tolerance, name
    before, after = source.pointFloatAttribValues("hs"), lossy.pointFloatAttribValues("hs")
    assert source.pointFloatAttribValuesAsString("hs")[:40] == lossy.pointFloatAttribValuesAsString("hs")[:40]
    for a, b in zip(before, after):
        if math.isfinite(a):
            assert abs(a - b) <= tolerance
    assert max(abs(a - b) for a, b in zip(source.primFloatAttribValues("pf"), lossy.primFloatAttribValues("pf"))) <= tolerance
    for name in ("i8", "u8", "i16", "i32", "i64", "ids", "shuffled", "const"):
        assert source.pointIntAttribValues(name) == lossy.pointIntAttribValues(name), name
    assert source.primIntAttribValues("pi") == lossy.primIntAttribValues("pi")
    assert source.vertexIntAttribValues("vi") == lossy.vertexIntAttribValues("vi")
    print("Float16 and integer attribute streams round trip")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("directory", type=Path)
    parser.add_argument("--background", action="store_true")
    args = parser.parse_args()
    output = args.directory.resolve()
    output.mkdir(parents=True, exist_ok=True)
    hou.hipFile.setName((output / "SmallCache_Geo.hiplc").as_posix())
    obj = hou.node("/obj").createNode("geo", "geo_test")
    cloud = stash(obj, point_cloud(8253, special_values=True), "cloud")
    surface = stash(obj, mesh(98), "surface")
    writer = obj.createNode("smallcache_geo", "writer")
    reader = obj.createNode("smallcache_geo", "reader")
    reader.parm("loadfromdisk").set(1)
    cache = obj.createNode("smallcache_geo")
    assert cache.type().description() == "SmallCache Geo"
    available = hou.sopNodeTypeCategory().nodeTypes()
    types = {name for name in available if name.startswith("smallcache_")}
    assert types == {"smallcache_vdb", "smallcache_geo"}, types

    for kind, source in (("particles", cloud), ("surface", surface), ("empty", stash(obj, hou.Geometry(), "empty"))):
        writer.setInput(0, source)
        path = output / f"{kind}.smallgeo"
        set_path(writer, path)
        set_path(reader, path)
        expected = cooked(source)
        save(writer)
        actual = cooked(reader)
        assert_structure(expected, actual)
        assert expected.pointFloatAttribValuesAsString("P") == actual.pointFloatAttribValuesAsString("P")
        if kind == "particles":
            assert expected.pointIntAttribValues("id") == actual.pointIntAttribValues("id")
            assert expected.pointStringAttribValues("label") == actual.pointStringAttribValues("label")
            expected_bits = expected.pointFloatAttribValuesAsString("signed")
            actual_bits = actual.pointFloatAttribValuesAsString("signed")
            assert expected_bits == actual_bits, (expected_bits[:16].hex(), actual_bits[:16].hex())
        if kind == "surface":
            assert expected.vertexFloatAttribValues("uv") == actual.vertexFloatAttribValues("uv")
            assert expected.primFloatAttribValues("foam") == actual.primFloatAttribValues("foam")
            assert expected.attribValue("time_window") == actual.attribValue("time_window")
            assert expected.attribValue("samples") == actual.attribValue("samples")
            assert expected.attribValue("tags") == actual.attribValue("tags")
        expected.saveToFile((output / f"{kind}.bgeo.sc").as_posix())
        print(f"{kind} lossless: {path.stat().st_size} bytes vs {(output / f'{kind}.bgeo.sc').stat().st_size} native")

    packed = obj.createNode("pack")
    packed.setInput(0, surface)
    writer.setInput(0, packed)
    set_path(writer, output / "packed.smallgeo")
    set_path(reader, output / "packed.smallgeo")
    save(writer)
    original_pack, = cooked(packed).prims()
    restored_pack, = cooked(reader).prims()
    assert original_pack.type() == restored_pack.type()
    assert original_pack.fullTransform() == restored_pack.fullTransform()
    unpacked = obj.createNode("unpack")
    unpacked.setInput(0, reader)
    assert_structure(cooked(surface), cooked(unpacked))

    interleaved = stash(obj, interleaved_vertices(), "interleaved")
    writer.setInput(0, interleaved)
    set_path(writer, output / "interleaved.smallgeo")
    set_path(reader, output / "interleaved.smallgeo")
    save(writer)
    expected, actual = cooked(interleaved), cooked(reader)
    assert_structure(expected, actual)
    assert expected.vertexFloatAttribValues("corner") == actual.vertexFloatAttribValues("corner")

    check_lossy_overrides(obj, writer, reader, surface, output)
    check_predictive_cache(obj, cache, surface, interleaved, output)
    check_predictive_topology(obj, cache, output)

    switch = obj.createNode("switch")
    switch.setInput(0, cloud)
    switch.setInput(1, surface)
    switch.parm("input").setExpression("$F % 2")
    cache.setInput(0, switch)
    set_path(cache, output / "sequence.$F4.smallgeo")
    set_path(reader, output / "sequence.$F4.smallgeo")
    set_preset(cache, "custom")
    cache.parm("positionerror").set(0.005)
    cache.parm("attributeerror").set(0.002)
    cache.parm("attributepattern").set("v uv foam id signed")
    cache.parm("frame_mode").set("range")
    set_range(cache, 1, 3, 1)
    hou.setFrame(2)
    save(cache, frames=3)
    assert cache.parm("loadfromdisk").eval()
    for frame in (3, 2, 1):
        hou.setFrame(frame)
        expected = cooked(switch)
        actual = cooked(cache)
        assert_structure(expected, actual)
        expected_p = expected.pointFloatAttribValues("P")
        actual_p = actual.pointFloatAttribValues("P")
        max_error = max(math.dist(expected_p[i:i+3], actual_p[i:i+3]) for i in range(0, len(expected_p), 3))
        assert 0 < max_error <= 0.00500001, max_error
        for owner, name in (("point", "v"), ("vertex", "uv"), ("prim", "foam")):
            if getattr(expected, f"find{owner.capitalize()}Attrib")(name) is None:
                continue
            values = f"{owner}FloatAttribValues"
            error = max(abs(a - b) for a, b in zip(getattr(expected, values)(name), getattr(actual, values)(name)))
            assert 0 < error <= 0.00200001, (name, error)
        if expected.findGlobalAttrib("time_window") is not None:
            assert expected.attribValue("time_window") == actual.attribValue("time_window")
        else:
            assert expected.pointIntAttribValues("id") == actual.pointIntAttribValues("id")
            expected_signed = expected.pointFloatAttribValuesAsString("signed")
            assert expected_signed == actual.pointFloatAttribValuesAsString("signed")
        assert actual.pointFloatAttribValuesAsString("P") == cooked(reader).pointFloatAttribValuesAsString("P")
        print(f"Frame {frame} max position error {max_error:.7g}")

    invalid = output / "corrupted.smallgeo"
    data = bytearray((output / "sequence.0002.smallgeo").read_bytes())
    data[52] ^= 1
    invalid.write_bytes(data)
    set_path(reader, invalid)
    reader.parm("reload").pressButton()
    try:
        reader.cook(force=True)
    except hou.OperationFailed:
        pass
    assert any("checksum" in error for error in reader.errors()), reader.errors()

    def attribute_roundtrip(geometry, tolerance):
        source = stash(obj, geometry, "attribute_storage_roundtrip")
        writer.setInput(0, source)
        path = output / "attribute-storage.smallgeo"
        set_path(writer, path)
        set_path(reader, path)
        set_preset(writer, "lossless")
        if tolerance is not None:
            writer.parm("preset").set("custom")
            writer.parm("attributeerror").set(tolerance)
            writer.parm("attributepattern").set("*")
        save(writer)
        reader.parm("reload").pressButton()
        return cooked(reader)

    check_numeric_attributes(numeric_storage_geometry(obj), attribute_roundtrip)

    if args.background:
        set_path(cache, output / "background.$F4.smallgeo")
        cache.parm("loadfromdisk").set(0)
        cache.parm("predictive").set(1)
        cache.parm("attributeoverrides").set(1)
        attribute_rule(cache, 1, "point", "v", "exact")
        hou.setFrame(2)
        cache.parm("background_save").pressButton()
        wait_for(cache, lambda state: state["phase"] == "complete" and not cache.parm("background_active").eval())
        assert cache.parm("loadfromdisk").eval()
        expected, actual = cooked(switch), cooked(cache)
        assert_structure(expected, actual)
        assert expected.pointFloatAttribValuesAsString("v") == actual.pointFloatAttribValuesAsString("v")
    print("SmallCache Geo checks passed")


if __name__ == "__main__":
    main()
