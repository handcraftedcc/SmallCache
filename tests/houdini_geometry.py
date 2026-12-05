"""Exercise the SmallCache Geo SOPs with Houdini 22 hython."""

import argparse
import json
import math
from pathlib import Path
import random
import struct
import zlib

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


def save(node, frames=1):
    node.parm("save").pressButton()
    expected = f"Saved {frames} frame" + ("s" if frames != 1 else "")
    assert node.parm("status").eval() == expected, node.parm("status").eval()


def stash(obj, geometry, name):
    node = obj.createNode("stash", name)
    node.parm("stash").set(geometry)
    return node


def prototype_frame(path, predicted, bad_index=False):
    point_codes = ((0, 0, 0), (4, 0, 0), (4, 4, 0), (0, 4, 0), (8, 0, 0), (8, 4, 0))
    quads = ((1, 2, 3, 0), (4, 5, 2, 1))
    point_uv = point_codes
    corner_uv = [point_uv[p] for quad in quads for p in quad]
    corner_uv[6] = (0, 8, 0)
    meta = {"position_step": 0.25, "uv_step": 0.125, "groups": ["front", "shared"],
            "polygon": "closed quads", "uv_default": [0.0, 0.125, 0.25],
            "uv_qualifier": "Texture Coord", "streams": {}}
    parts = []

    def stream(name, rows, prediction=0):
        if prediction == 2:
            rows = [rows[0]] + [tuple(a - b for a, b in zip(current, previous))
                                 for previous, current in zip(rows, rows[1:])]
        raw = struct.pack("<" + "i" * sum(map(len, rows)), *(value for row in rows for value in row))
        # C-Blosc's memcpy block representation is valid for tiny uncompressed streams.
        block = struct.pack("<BBBBIII", 2, 1, 2, 4, len(raw), len(raw), len(raw) + 16) + raw
        meta["streams"][name] = [[len(rows), len(rows[0])], "<i4", prediction, len(block)]
        parts.append(block)

    if predicted:
        order = tuple(dict.fromkeys(p for quad in quads for p in quad))
        zz = lambda value: 2 * value if value >= 0 else -2 * value - 1
        tracks = tuple(tuple(map(zz, (track[0], *(b - a for a, b in zip(track, track[1:])))))
                       for track in zip(*(point_codes[p] for p in order)))
        stream("positions_first_use", tracks)
        stream("indices_planar", list(zip(*quads)))
        stream("point_uv", point_uv, 2)
        stream("seam_uv", (corner_uv[6],))
        stream("seam_locations", ((6,),))
    else:
        stream("positions", point_codes)
        stream("indices", ((99, *quads[0][1:]), quads[1]) if bad_index else quads)
        stream("uv", corner_uv)
    stream("groups", ((3,), (2,)), 2)
    metadata = json.dumps(meta).encode()
    body = metadata + b"".join(parts)
    path.write_bytes(struct.pack("<4sII", b"SCPG", len(metadata), zlib.crc32(body)) + body)
    return point_codes, quads, corner_uv


def check_experimental_loader(reader, output):
    def fails(path, message):
        set_path(reader, path)
        try:
            reader.cook(force=True)
        except hou.OperationFailed:
            pass
        assert any(message in error for error in reader.errors()), reader.errors()

    direct = output / "direct.scgeo-probe"
    predicted = output / "predicted.scgeo-probe"
    positions, quads, uv = prototype_frame(direct, predicted=False)
    prototype_frame(predicted, predicted=True)
    fails(direct, ".fcache")
    reader.parm("experimentalprototype").set(1)
    for path in (predicted, direct):
        set_path(reader, path)
        geo = cooked(reader)
        assert geo.pointFloatAttribValues("P") == tuple(x * 0.25 for p in positions for x in p)
        assert geo.vertexFloatAttribValues("uv") == tuple(x * 0.125 for p in uv for x in p)
        attr = geo.findVertexAttrib("uv")
        assert attr.qualifier() == "Texture Coord" and attr.defaultValue() == (0.0, 0.125, 0.25)
        assert tuple(tuple(v.point().number() for v in p.vertices()) for p in geo.prims()) == quads
        assert all(p.isClosed() for p in geo.prims())
        assert [p.number() for p in geo.findPrimGroup("front").prims()] == [0]
        assert [p.number() for p in geo.findPrimGroup("shared").prims()] == [0, 1]
    invalid = output / "invalid-index.scgeo-probe"
    prototype_frame(invalid, predicted=False, bad_index=True)
    fails(invalid, "invalid point index")
    checksum = output / "invalid-checksum.scgeo-probe"
    checksum.write_bytes(direct.read_bytes()[:-1])
    fails(checksum, "checksum")
    reader.parm("experimentalprototype").set(0)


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
    path = output / "attribute-overrides.fcache"
    set_path(writer, path)
    set_path(reader, path)
    writer.parm("preset").set("balanced")
    writer.parm("overridepositionerror").set(1)
    writer.parm("positionerror").set(0)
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

    writer.parm("preset").set("lossless")
    writer.updateParmStates()
    assert writer.parm("positionerror").isHidden()
    assert writer.parm("attributeoverrides").isHidden()
    save(writer)
    reader.parm("reload").pressButton()
    actual = cooked(reader)
    assert expected.pointFloatAttribValues("foam") == actual.pointFloatAttribValues("foam")
    assert expected.primFloatAttribValues("foam") == actual.primFloatAttribValues("foam")


def experimental_sources(obj, surface):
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
    return stash(obj, mixed, "experimental_polys"), stash(obj, cloud, "experimental_points")


def experimental_chunk_kinds(data):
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


def check_experimental_cache(obj, cache, surface, interleaved, output):
    mixed, cloud = experimental_sources(obj, surface)
    cache.parm("experimentalprototype").set(1)
    cache.parm("preset").set("compact")
    cache.parm("attributeoverrides").set(1)
    attribute_rule(cache, 1, "vertex", "uv", "absolute", 0.001)
    for name, source in (("mixed", mixed), ("pointcloud", cloud), ("interleaved", interleaved)):
        cache.parm("loadfromdisk").set(0)
        cache.setInput(0, source)
        path = output / f"experimental-{name}.fcache"
        set_path(cache, path)
        expected = cooked(source)
        save(cache)
        assert cache.parm("loadfromdisk").eval()
        data = path.read_bytes()
        assert struct.unpack_from("<4sHH", data) == (b"SCGE", 1, 1)
        actual = cooked(cache)
        assert_structure(expected, actual)
        left, right = expected.pointFloatAttribValues("P"), actual.pointFloatAttribValues("P")
        error = max(math.dist(left[i:i+3], right[i:i+3]) for i in range(0, len(left), 3))
        assert error <= 0.005000001
        if name == "mixed":
            assert {7, 10, 11, 12} <= experimental_chunk_kinds(data)
            assert 0 < error
            a, b = expected.vertexFloatAttribValues("uv"), actual.vertexFloatAttribValues("uv")
            assert 0 < max(abs(x - y) for x, y in zip(a, b)) <= 0.001
            assert expected.primStringAttribValues("name") == actual.primStringAttribValues("name")
            assert expected.vertexFloatAttribValues("uv") == cooked(source).vertexFloatAttribValues("uv")
        elif name == "pointcloud":
            assert {8, 9} <= experimental_chunk_kinds(data)
            assert 0 < error
            assert expected.pointIntAttribValues("id") == actual.pointIntAttribValues("id")
            assert expected.pointStringAttribValues("label") == actual.pointStringAttribValues("label")
        else:
            assert expected.vertexFloatAttribValues("corner") == actual.vertexFloatAttribValues("corner")

    # A disabled experimental setting can still play a frame that describes its own layout.
    cache.parm("experimentalprototype").set(0)
    assert_structure(expected, cooked(cache))
    cache.parm("loadfromdisk").set(0)
    cache.parm("attributeoverrides").set(0)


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
    writer = obj.createNode("smallcache_geo_encode")
    reader = obj.createNode("smallcache_geo_decode")
    cache = obj.createNode("smallcache_geo")
    assert writer.type().description() == "SmallCache Geo Encode"
    assert reader.type().description() == "SmallCache Geo Decode"
    assert cache.type().description() == "SmallCache Geo"
    available = hou.sopNodeTypeCategory().nodeTypes()
    visible = {name for name, node_type in available.items()
               if name.startswith("smallcache_") and not node_type.hidden()}
    assert visible == {"smallcache_vdb", "smallcache_geo"}, visible
    cache.parm("loadfromdisk").set(1)
    check_experimental_loader(cache, output)
    cache.parm("loadfromdisk").set(0)

    for kind, source in (("particles", cloud), ("surface", surface), ("empty", stash(obj, hou.Geometry(), "empty"))):
        writer.setInput(0, source)
        path = output / f"{kind}.fcache"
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
    set_path(writer, output / "packed.fcache")
    set_path(reader, output / "packed.fcache")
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
    set_path(writer, output / "interleaved.fcache")
    set_path(reader, output / "interleaved.fcache")
    save(writer)
    expected, actual = cooked(interleaved), cooked(reader)
    assert_structure(expected, actual)
    assert expected.vertexFloatAttribValues("corner") == actual.vertexFloatAttribValues("corner")

    check_lossy_overrides(obj, writer, reader, surface, output)
    check_experimental_cache(obj, cache, surface, interleaved, output)

    switch = obj.createNode("switch")
    switch.setInput(0, cloud)
    switch.setInput(1, surface)
    switch.parm("input").setExpression("$F % 2")
    cache.setInput(0, switch)
    set_path(cache, output / "sequence.$F4.fcache")
    set_path(reader, output / "sequence.$F4.fcache")
    cache.parm("preset").set("custom")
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

    invalid = output / "corrupted.fcache"
    data = bytearray((output / "sequence.0002.fcache").read_bytes())
    data[52] ^= 1
    invalid.write_bytes(data)
    set_path(reader, invalid)
    reader.parm("reload").pressButton()
    try:
        reader.cook(force=True)
    except hou.OperationFailed:
        pass
    assert any("checksum" in error for error in reader.errors()), reader.errors()

    if args.background:
        set_path(cache, output / "background.$F4.fcache")
        cache.parm("loadfromdisk").set(0)
        cache.parm("experimentalprototype").set(1)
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
