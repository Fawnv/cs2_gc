r"""Models out of OBJ / GLB / glTF into a compiled Source 2 model (.vmdl_c) for the weapon editor.

A knife for the game is a model with the base weapon's skeleton and one material. The game's own
weapon models are simple: positions (3 floats), uv (2 half floats) and a compressed normal, one
uint32 per vertex of blend indices, 16-bit triangle indices. This module builds exactly that, the
skeleton comes from a game model used as the template (the entry the weapon copies in
scripts/weapons.vdata_c names the same skeleton), and the bones are copied pose and all.

    python tools\weapon_model.py --template "weapons/models/knife/knife_karambit/weapon_knife_karambit" \
        --cs2 "<CS2 folder>" --model my_knife.glb --out my_knife.vmdl_c

The model has to be built in the template's bone frame: the game puts the weapon's origin at the
grip and runs the blade along +z (see `ModelInfo.frame`). Anything else is turned and scaled to fit:
`--fit` keeps the proportions, `--align` turns the mesh so its longest side lies along z.
"""
import argparse
import json
import os
import struct
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import source2 as s2  # noqa: E402

# the game's weapon models: POSITION (R32G32B32_FLOAT), TEXCOORD0 (R16G16_SINT, scaled by 32767),
# NORMAL (CompressedTangentFrame) and BLENDINDICES (R8G8B8A8), 24 bytes per vertex
VERTEX_SIZE = 24
FMT_POSITION, FMT_UV, FMT_NORMAL, FMT_BLEND = 6, 37, 42, 30


# ------------------------------------------------------------------------ reading

class Mesh:
    """One material's triangles: positions (n, 3), uv (n, 2), normals (n, 3) or None, triangles (m, 3)."""

    def __init__(self, position, uv, normal, triangles, name="", texture=None):
        self.position = np.asarray(position, np.float64).reshape(-1, 3)
        self.uv = np.asarray(uv, np.float64).reshape(-1, 2) if uv is not None else np.zeros((len(self.position), 2))
        self.normal = np.asarray(normal, np.float64).reshape(-1, 3) if normal is not None else None
        self.triangles = np.asarray(triangles, np.int64).reshape(-1, 3)
        self.name = name
        self.texture = texture  # a PNG path (glTF), for the editor's texture box

    def __len__(self):
        return len(self.position)

    def bounds(self):
        return self.position.min(0), self.position.max(0)


def read_obj(path, log=print):
    """An OBJ (and a `.mtl` next to it for the diffuse picture) as one Mesh per object/group."""
    positions, uvs, normals = [], [], []
    meshes = {}
    order = []
    current = "default"
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            parts = line.split()
            if not parts:
                continue
            tag = parts[0]
            if tag == "v":
                positions.append([float(v) for v in parts[1:4]])
            elif tag == "vt":
                uvs.append([float(parts[1]), float(parts[2]) if len(parts) > 2 else 0.0])
            elif tag == "vn":
                normals.append([float(v) for v in parts[1:4]])
            elif tag in ("o", "g"):
                current = " ".join(parts[1:]) or "default"
                if current not in meshes:
                    meshes[current] = {"v": [], "vt": [], "vn": [], "f": []}
                    order.append(current)
            elif tag == "f":
                if current not in meshes:
                    meshes[current] = {"v": [], "vt": [], "vn": [], "f": []}
                    order.append(current)
                corners = []
                for corner in parts[1:]:
                    bits = corner.split("/")
                    vi = int(bits[0]) - 1
                    ti = int(bits[1]) - 1 if len(bits) > 1 and bits[1] else None
                    ni = int(bits[2]) - 1 if len(bits) > 2 and bits[2] else None
                    corners.append((vi, ti, ni))
                meshes[current]["f"].append(corners)
    if not positions:
        raise ValueError("this OBJ has no vertices")
    pos = np.array(positions, np.float64)
    uv = np.array(uvs, np.float64) if uvs else None
    nrm = np.array(normals, np.float64) if normals else None
    texture = _obj_texture(path)
    out = []
    for name in order:
        mesh = meshes[name]
        if not mesh["f"]:
            continue
        remap = {}
        vertices, face_uv, face_n, indices = [], [], [], []
        for corners in mesh["f"]:
            polygon = []
            for vi, ti, ni in corners:
                key = (vi, ti, ni)
                if key not in remap:
                    remap[key] = len(vertices)
                    vertices.append(pos[vi])
                    face_uv.append(uv[ti] if (uv is not None and ti is not None and ti < len(uv)) else (0.0, 0.0))
                    face_n.append(nrm[ni] if (nrm is not None and ni is not None and ni < len(nrm)) else (0.0, 0.0, 0.0))
                polygon.append(remap[key])
            for i in range(1, len(polygon) - 1):  # fan triangulation of any polygon
                indices.append([polygon[0], polygon[i], polygon[i + 1]])
        normal = np.array(face_n) if nrm is not None else None
        if normal is not None and not np.any(np.abs(normal) > 1e-9):
            normal = None
        out.append(Mesh(vertices, face_uv, normal, indices, name, texture))
    if not out:
        raise ValueError("this OBJ has no faces")
    return out


def _obj_texture(path):
    """The first `map_Kd` of the .mtl next to the OBJ, if the file is there."""
    mtl = os.path.splitext(path)[0] + ".mtl"
    if not os.path.exists(mtl):
        return None
    try:
        with open(mtl, encoding="utf-8", errors="replace") as f:
            text = f.read()
    except OSError:
        return None
    for line in text.splitlines():
        if line.strip().lower().startswith("map_kd"):
            picture = os.path.join(os.path.dirname(os.path.abspath(path)), line.split(None, 1)[-1].strip())
            return picture if os.path.exists(picture) else None
    return None


def read_gltf(path, log=print):
    """A .glb (binary glTF) or a .gltf with its .bin next to it: one Mesh per primitive."""
    if path.lower().endswith(".glb"):
        with open(path, "rb") as f:
            blob = f.read()
        if blob[:4] != b"glTF":
            raise ValueError("this isn't a .glb: no glTF header")
        _, version, length = struct.unpack_from("<III", blob, 0)
        if version != 2:
            raise ValueError(f"glTF version {version} isn't supported, v2 is")
        offset, doc, binary = 12, None, b""
        while offset < min(length, len(blob)):
            chunk_len, chunk_type = struct.unpack_from("<II", blob, offset)
            chunk = blob[offset + 8:offset + 8 + chunk_len]
            if chunk_type == 0x4E4F534A:
                doc = json.loads(chunk.rstrip(b"\0 ").decode("utf-8"))
            elif chunk_type == 0x004E4942:
                binary = chunk
            offset += 8 + chunk_len + (-chunk_len % 4)
        if doc is None:
            raise ValueError("the .glb has no JSON chunk")
    else:
        with open(path, encoding="utf-8") as f:
            doc = json.loads(f.read())
        binary = b""
        for buffer in doc.get("buffers", []):
            uri = buffer.get("uri", "")
            if uri and not uri.startswith("data:"):
                target = os.path.join(os.path.dirname(os.path.abspath(path)), uri)
                if os.path.exists(target):
                    with open(target, "rb") as f:
                        binary = f.read()
                    break
    view_data = _gltf_accessors(doc, binary, os.path.dirname(os.path.abspath(path)))
    out = []
    folder = os.path.dirname(os.path.abspath(path))
    for node_index, node in enumerate(doc.get("nodes", [])):
        mesh_index = node.get("mesh")
        if mesh_index is None or mesh_index >= len(doc.get("meshes", [])):
            continue
        for primitive in doc["meshes"][mesh_index].get("primitives", []):
            if primitive.get("mode", 4) != 4:
                continue  # triangles only
            attrs = primitive.get("attributes", {})
            position = view_data(attrs.get("POSITION"))
            if position is None:
                continue
            uv = view_data(attrs.get("TEXCOORD_0"))
            normal = view_data(attrs.get("NORMAL"))
            indices = view_data(primitive.get("indices"))
            if indices is None:
                indices = np.arange(len(position)).reshape(-1, 3)
            texture = _gltf_texture(doc, primitive, folder)
            name = node.get("name") or doc["meshes"][mesh_index].get("name") or f"mesh{node_index}"
            out.append(Mesh(position, uv, normal, indices.astype(np.int64).reshape(-1, 3), name, texture))
    if not out:
        raise ValueError("this glTF has no triangle meshes")
    return out


def _gltf_accessors(doc, binary, folder):
    """(accessor index) -> a numpy array, or None. Handles the float / uint component types."""
    counts = {"SCALAR": 1, "VEC2": 2, "VEC3": 3, "VEC4": 4}
    dtypes = {5120: "<i1", 5121: "<u1", 5122: "<i2", 5123: "<u2", 5125: "<u4", 5126: "<f4"}
    views = doc.get("bufferViews") or []
    accessors = doc.get("accessors") or []
    blobs = {}

    def read_buffer(index):
        if index not in blobs:
            buffer = doc["buffers"][index]
            uri = buffer.get("uri")
            if not uri:
                blobs[index] = binary
            elif uri.startswith("data:"):
                import base64
                blobs[index] = base64.b64decode(uri.split(",", 1)[1])
            else:
                with open(os.path.join(folder, uri), "rb") as f:
                    blobs[index] = f.read()
        return blobs[index]

    def get(index):
        if index is None or index >= len(accessors):
            return None
        accessor = accessors[index]
        view = views[accessor["bufferView"]]
        dtype = np.dtype(dtypes[accessor["componentType"]])
        n = counts.get(accessor["type"], 1)
        stride = view.get("byteStride") or n * dtype.itemsize
        start = view.get("byteOffset", 0) + accessor.get("byteOffset", 0)
        raw = read_buffer(view.get("buffer", 0))
        data = np.frombuffer(raw, dtype, count=accessor["count"] * n, offset=start) if stride == n * dtype.itemsize \
            else np.stack([np.frombuffer(raw, dtype, count=n, offset=start + i * stride) for i in range(accessor["count"])])
        out = data.reshape(accessor["count"], n).astype(np.float64 if dtype.kind == "f" else np.int64)
        if accessor.get("normalized"):
            info = np.iinfo(dtype)
            out = np.clip(out / info.max, -1 if dtype.kind == "i" else 0, 1)
        return out

    return get


def _gltf_texture(doc, primitive, folder):
    """The base colour picture of the primitive's material, if it is in the file."""
    import base64
    material = doc["materials"][primitive["material"]] if "material" in primitive \
        and primitive["material"] < len(doc.get("materials", [])) else None
    if material is None:
        return None
    info = (material.get("pbrMetallicRoughness") or {}).get("baseColorTexture")
    if not info:
        return None
    textures = doc.get("textures", [])
    images = doc.get("images", [])
    if info.get("index", 0) >= len(textures):
        return None
    source = textures[info["index"]].get("source")
    if source is None or source >= len(images):
        return None
    image = images[source]
    uri = image.get("uri")
    if not uri:
        return None  # a picture inside a bufferView: rare, left to the texture box
    if uri.startswith("data:"):
        return "data:" + uri.split(",", 1)[0] + "," + uri.split(",", 1)[1]
    target = os.path.join(folder, uri)
    return target if os.path.exists(target) else None


def read_model(path, log=print):
    lower = path.lower()
    if lower.endswith(".obj"):
        return read_obj(path, log)
    if lower.endswith((".glb", ".gltf")):
        return read_gltf(path, log)
    raise ValueError("give a .obj, .glb or .gltf file")


# ------------------------------------------------------------------------ fitting

def merge(meshes):
    """All the meshes as one: positions and uv concatenated, the triangles offset."""
    position, uv, normal, tris, off = [], [], [], [], 0
    has_normal = all(m.normal is not None for m in meshes)
    for mesh in meshes:
        position.append(mesh.position)
        uv.append(mesh.uv)
        if has_normal:
            normal.append(mesh.normal)
        tris.append(mesh.triangles + off)
        off += len(mesh)
    return Mesh(np.concatenate(position), np.concatenate(uv),
                np.concatenate(normal) if has_normal else None, np.concatenate(tris))


def fit(mesh, size, align, log=print):
    """The mesh in the game's weapon frame: the longest side along +z (when `align`), the middle of
    the bounding box at the origin, the longest side `size` units long. Knives are about 5-20.

    The axes are picked by the model's own bounding box, not by PCA: a curved blade (a karambit, a
    claw) spreads diagonally, and the principal axis of a hook runs across its curve instead of along
    the weapon, which turned a claw into a fat slab."""
    position = mesh.position.copy()
    axes = np.eye(3)
    if align:
        extents = np.ptp(position, axis=0)
        order = np.argsort(extents)[::-1]
        length, height, depth = order[0], order[1], order[2]
        # a right-handed frame with the long side on z, the flat side facing +x (the game's knives lie
        # in the y/z plane and are thinnest along x)
        axes = np.stack([
            np.eye(3)[depth], np.eye(3)[height], np.eye(3)[length],
        ], 1)
        if np.linalg.det(axes) < 0:
            axes[:, 0] = -axes[:, 0]
        position = position @ axes
    normal = mesh.normal @ axes if (mesh.normal is not None and align) else mesh.normal
    position -= (position.min(0) + position.max(0)) / 2
    span = float(np.ptp(position[:, 2])) if align else float(np.ptp(position, axis=0).max())
    if span <= 0:
        raise ValueError("the model has no size")
    position *= size / span
    log(f"  fitted: {len(position)} vertices, {len(mesh.triangles)} triangles, length {size} units")
    return Mesh(position, mesh.uv, normal, mesh.triangles, mesh.name)


def _normals(mesh):
    """Per-vertex normals from the triangles (area weighted), for models that have none."""
    n = np.zeros_like(mesh.position)
    if len(mesh.triangles) == 0:
        raise ValueError("the model has no triangles")
    a, b, c = (mesh.position[mesh.triangles[:, i]] for i in range(3))
    face = np.cross(b - a, c - a)
    for i in range(3):
        np.add.at(n, mesh.triangles[:, i], face)
    length = np.linalg.norm(n, axis=1, keepdims=True)
    if (length < 1e-12).all():
        return None
    return n / np.maximum(length, 1e-12)


# ------------------------------------------------------------------------ writing

def _bone_indices(mesh, bone, log=print):
    """One uint32 per vertex: every vertex rides `bone`, the game's own first skinned bone of the
    template. A custom blade has no weights to offer; the game's knives likewise put a whole blade on
    one bone (butterfly, for one, has the blade, the front, the rear and the lock as separate bones).
    """
    return np.full(len(mesh.position), int(bone), np.uint32)


def _block_at(res, index):
    """A compiled file can hold several MVTX / MIDX / MDAT blocks (a gun has body_legacy and body_hd);
    every descriptor names its block by index, so look them up that way instead of by fourcc."""
    if index is None or index < 0 or index >= len(res.blocks):
        raise ValueError(f"the template has no block {index}")
    return res.blocks[index][1]


def layout(template_blob, mesh_index=0):
    """How the template's vertex buffer is laid out: (element size, [fields]) where each field is
    (semantic, semantic index, format, offset). Guns add a second uv (TEXCOORD 1) and use a 28-byte
    vertex; knives have 24."""
    res = s2.Resource.parse(template_blob)
    ctrl = s2.KV3(res.block("CTRL")).decode()
    mesh = ctrl["embedded_meshes"][mesh_index]
    vb = mesh["m_vertexBuffers"][0]
    return vb["m_nElementSizeInBytes"], _fields(ctrl, mesh_index)


def build(mesh, template_blob, bone, material, log=print, mesh_index=None):
    """The compiled .vmdl_c: the template's blocks (skeleton, physics, sequences, references) with our
    geometry in MVTX / MIDX and the draw calls' counts and material in MDAT/CTRL. The vertex is
    written by the mesh's own layout (`layout`), so a gun's extra uv is filled in.

    `mesh_index=None` fills every embedded mesh of the template: a gun ships a legacy and a
    high-detail mesh, and the client may pick either."""
    if len(mesh.position) > 65535:
        raise ValueError(f"{len(mesh.position)} vertices is over the 16-bit index limit: split the model")
    res = s2.Resource.parse(template_blob)
    ctrl = s2.KV3(res.block("CTRL"))
    root = ctrl.nodes()
    meshes = root.get("embedded_meshes")
    if meshes is None or not meshes.v:
        raise ValueError("the template model has no embedded mesh")
    wanted = range(len(meshes.v)) if mesh_index is None else [mesh_index]

    n = len(mesh.position)
    normal = mesh.normal if mesh.normal is not None else _normals(mesh)
    if normal is None:
        raise ValueError("the model has no normals and none could be made from its triangles")
    normal = normal / np.maximum(np.linalg.norm(normal, axis=1, keepdims=True), 1e-12)
    indices = mesh.triangles.reshape(-1).astype("<u2")

    for index in wanted:
        entry = meshes.v[index]
        vertex_buffers = entry.get("m_vertexBuffers")
        index_buffers = entry.get("m_indexBuffers")
        if vertex_buffers is None or index_buffers is None:
            raise ValueError("the template model has no vertex / index buffer")
        size, fields = layout(template_blob, index)

        rows = np.zeros((n, size), np.uint8)
        for semantic, uv_index, fmt, offset in fields:
            if semantic == "POSITION" and fmt == 6:
                rows[:, offset:offset + 12] = mesh.position.astype("<f4").view(np.uint8).reshape(n, 12)
            elif semantic == "TEXCOORD":
                _write_uv(rows, offset, fmt, mesh.uv)
            elif semantic == "NORMAL" and fmt == 42:
                rows[:, offset:offset + 4] = s2.pack_normals(normal).astype("<u4").view(np.uint8).reshape(n, 4)
            elif semantic == "BLENDINDICES" and fmt == 30:
                rows[:, offset:offset + 4] = np.repeat(_bone_indices(mesh, bone).astype(np.uint8).reshape(n, 1), 4, axis=1)

        vb, ib = vertex_buffers.v[0], index_buffers.v[0]
        for descriptor, data in ((vb, rows), (ib, indices)):
            block = descriptor.get("m_nBlockIndex").v
            res.blocks[block] = (res.blocks[block][0], data.tobytes())
            descriptor.get("m_nElementCount").set(len(data))
            descriptor.get("m_bMeshoptCompressed").set(False)
            sequence = descriptor.get("m_bMeshoptIndexSequence")
            if sequence is not None:
                sequence.set(False)

        mdat_index = entry.get("m_nDataBlock").v
        mdat = s2.KV3(_block_at(res, mdat_index))
        mdat_root = mdat.nodes()
        scene = mdat_root.get("m_sceneObjects")
        if scene is None or not scene.v:
            raise ValueError("the template model has no scene object")
        draws = scene.v[0].get("m_drawCalls")
        if draws is None or not draws.v:
            raise ValueError("the template model has no draw call")
        # A registered draw can bind a GPU buffer even with zero indices (e.g. the Zeus charge meter).
        # Remove template accessory draws and keep their original buffers valid for mesh loading.
        draw = draws.v[0]
        draws.v[:] = [draw]
        draw.get("m_nStartIndex").set(0)
        draw.get("m_nBaseVertex").set(0)
        draw.get("m_nVertexCount").set(n)
        draw.get("m_nIndexCount").set(int(len(indices)))
        if material:
            old = draw.get("m_material")
            if old is not None:
                old.set(material)
        bounds = scene.v[0].get("m_vMinBounds")
        bounds_max = scene.v[0].get("m_vMaxBounds")
        if bounds is not None and bounds_max is not None:
            lo, hi = mesh.position.min(0), mesh.position.max(0)
            for i in range(3):
                bounds.v[i].set(float(lo[i]))
                bounds_max.v[i].set(float(hi[i]))
        res.blocks[mdat_index] = ("MDAT", mdat.encode(mdat_root))

    res.set_block("CTRL", ctrl.encode(root))
    blob = res.build()
    _validate(blob)
    return blob


def _write_uv(rows, offset, fmt, uv):
    """uv of the mesh into a vertex. Format 37 is a signed 16-bit fraction, 34 a half float, 16 a
    float pair: the game uses the first two for its weapons."""
    n = len(uv)
    if fmt == 37:
        packed = np.clip(np.rint(uv * 32767), -32768, 32767).astype("<i2")
        rows[:, offset:offset + 4] = packed.view(np.uint8).reshape(n, 4)
    elif fmt == 34:
        rows[:, offset:offset + 4] = uv.astype("<f2").view(np.uint8).reshape(n, 4)
    elif fmt == 16:
        rows[:, offset:offset + 8] = uv.astype("<f4").view(np.uint8).reshape(n, 8)
    else:
        raise ValueError(f"TEXCOORD format {fmt} isn't supported")


def _validate(blob):
    """The same checks CSForge and s2.Model do: a bad model would make the game drop it."""
    res = s2.Resource.parse(blob)
    for block in ("MVTX", "MIDX", "MDAT", "CTRL"):
        if res.block(block) is None:
            raise ValueError(f"the built model has no {block}")
    for mesh in s2.KV3(res.block("CTRL")).decode()["embedded_meshes"]:
        metadata = s2.KV3(_block_at(res, mesh["m_nDataBlock"])).decode()
        for scene in metadata["m_sceneObjects"]:
            for draw in scene["m_drawCalls"]:
                bindings = [(mesh["m_indexBuffers"], draw["m_indexBuffer"])]
                bindings += [(mesh["m_vertexBuffers"], vb) for vb in draw["m_vertexBuffers"]]
                for buffers, binding in bindings:
                    slot = binding["m_hBuffer"]
                    if not 0 <= slot < len(buffers) or not buffers[slot]["m_nElementCount"] or not _block_at(res, buffers[slot]["m_nBlockIndex"]):
                        raise ValueError("a draw references an empty or missing mesh buffer")
    model = s2.Model(blob)
    if not model.draws or not len(model.draws[0]["triangles"]):
        raise ValueError("the built model has no triangles")


def skeleton(template_blob):
    """(bone names, their parents) of the template model's skeleton, in MDAT's order."""
    res = s2.Resource.parse(template_blob)
    mdat = s2.KV3(res.block("MDAT")).decode()
    bones = mdat["m_skeleton"]["m_bones"]
    return [b["m_boneName"] for b in bones], [b.get("m_parentName", "") for b in bones]


def template_bones(template_blob, mesh_index=0):
    """The bone indices the template's own vertices ride: the ones a flat model can be put on."""
    res = s2.Resource.parse(template_blob)
    ctrl = s2.KV3(res.block("CTRL")).decode()
    mesh = ctrl["embedded_meshes"][mesh_index]
    vb = mesh["m_vertexBuffers"][0]
    data = _block_at(res, vb["m_nBlockIndex"])
    size = vb["m_nElementSizeInBytes"]
    count = vb["m_nElementCount"]
    if vb.get("m_bMeshoptCompressed"):
        rows = s2.meshopt_decode_vertices(data, count, size)
    else:
        rows = np.frombuffer(data, np.uint8, count * size).reshape(count, size)
    # the blend indices field's offset: not always 20 (a gun's vertex is 28 bytes)
    offset = next((f[3] for f in _fields(ctrl, mesh_index) if f[0] == "BLENDINDICES"), 20)
    used = sorted({int(v) for v in np.unique(rows[:, offset]) if int(v) < 255})
    return used


def _fields(ctrl, mesh_index=0):
    mesh = ctrl["embedded_meshes"][mesh_index]
    vb = mesh["m_vertexBuffers"][0]
    return [(f["m_pSemanticName"], f["m_nSemanticIndex"], f["m_Format"], f["m_nOffset"])
            for f in vb["m_inputLayoutFields"]]


def read_mesh_file(path, log=print):
    """A model file of any supported format as one fitted Mesh plus the texture it came with."""
    meshes = read_model(path, log)
    if path.lower().endswith((".glb", ".gltf")):
        meshes = [_yup_to_zup(mesh) for mesh in meshes]
    merged = merge(meshes)
    texture = next((m.texture for m in meshes if m.texture), None)
    return merged, texture


def _yup_to_zup(mesh):
    """glTF is Y-up, the game's models are Z-up: (x, y, z) -> (x, -z, y). Without this the weapon
    ends up lying on its side and the editor stretches the wrong axis to the length."""
    p = mesh.position
    position = np.stack([p[:, 0], -p[:, 2], p[:, 1]], 1)
    normal = None
    if mesh.normal is not None:
        n = mesh.normal
        normal = np.stack([n[:, 0], -n[:, 2], n[:, 1]], 1)
    return Mesh(position, mesh.uv, normal, mesh.triangles, mesh.name, mesh.texture)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--cs2", help="CS2 folder (found through Steam when not given)")
    ap.add_argument("--template", required=True,
                    help="a game weapon model without _c, e.g. weapons/models/knife/knife_karambit/weapon_knife_karambit")
    ap.add_argument("--model", required=True, help="the .obj, .glb or .gltf to import")
    ap.add_argument("--out", required=True, help="where to write the .vmdl_c")
    ap.add_argument("--material", help="the material path the model should use (defaults to the template's)")
    ap.add_argument("--size", type=float, default=9.0, help="length of the weapon in game units (default 9)")
    ap.add_argument("--no-align", action="store_true", help="keep the model's own axes")
    ap.add_argument("--no-fit", action="store_true", help="keep the model's own size and position")
    args = ap.parse_args()
    cs2 = args.cs2
    if not cs2:
        from skin_editor import find_cs2 as find
        cs2 = find()
    if not cs2:
        sys.exit("CS2 not found through Steam: give --cs2 <CS2 folder>")
    import make_skin_mod as msm
    game = msm.Game(cs2)
    template = game.read(args.template + "_c")
    mesh, texture = read_mesh_file(args.model)
    if not args.no_fit:
        mesh = fit(mesh, args.size, not args.no_align)
    names, _ = skeleton(template)
    used = template_bones(template)
    bone = used[0] if used else 0
    blob = build(mesh, template, bone, args.material)
    out = args.out if args.out.endswith("_c") else args.out + "_c"
    with open(out, "wb") as f:
        f.write(blob)
    print(f"wrote {out}: {len(blob)} bytes, {len(mesh.position)} vertices, {len(mesh.triangles)} triangles, "
          f"bone {names[bone] if bone < len(names) else bone}")
    if texture:
        print(f"  texture next to it: {texture}")


if __name__ == "__main__":
    main()
