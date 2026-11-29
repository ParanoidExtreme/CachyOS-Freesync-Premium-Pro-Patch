#!/usr/bin/env python3
"""Read and decode HDR_OUTPUT_METADATA (plus Colorspace / max bpc) on a DRM connector.
Usage: hdrmeta.py [/dev/dri/cardN] [CONNECTOR-NAME]"""
import ctypes as C, os, struct, sys

dev = sys.argv[1] if len(sys.argv) > 1 else "/dev/dri/card1"
want = sys.argv[2] if len(sys.argv) > 2 else "DP-3"
drm = C.CDLL("libdrm.so.2")

class Res(C.Structure):
    _fields_ = [("count_fbs", C.c_int), ("fbs", C.POINTER(C.c_uint32)),
                ("count_crtcs", C.c_int), ("crtcs", C.POINTER(C.c_uint32)),
                ("count_connectors", C.c_int), ("connectors", C.POINTER(C.c_uint32)),
                ("count_encoders", C.c_int), ("encoders", C.POINTER(C.c_uint32)),
                ("min_width", C.c_uint32), ("max_width", C.c_uint32),
                ("min_height", C.c_uint32), ("max_height", C.c_uint32)]
class Conn(C.Structure):
    _fields_ = [("connector_id", C.c_uint32), ("encoder_id", C.c_uint32),
                ("connector_type", C.c_uint32), ("connector_type_id", C.c_uint32),
                ("connection", C.c_int), ("mmWidth", C.c_uint32), ("mmHeight", C.c_uint32),
                ("subpixel", C.c_int), ("count_modes", C.c_int), ("modes", C.c_void_p),
                ("count_props", C.c_int), ("props", C.POINTER(C.c_uint32)),
                ("prop_values", C.POINTER(C.c_uint64)),
                ("count_encoders", C.c_int), ("encoders", C.POINTER(C.c_uint32))]
class PropEnum(C.Structure):
    _fields_ = [("value", C.c_uint64), ("name", C.c_char * 32)]
class Prop(C.Structure):
    _fields_ = [("prop_id", C.c_uint32), ("flags", C.c_uint32), ("name", C.c_char * 32),
                ("count_values", C.c_int), ("values", C.POINTER(C.c_uint64)),
                ("count_enums", C.c_int), ("enums", C.POINTER(PropEnum)),
                ("count_blobs", C.c_int), ("blob_ids", C.POINTER(C.c_uint32))]
class Blob(C.Structure):
    _fields_ = [("id", C.c_uint32), ("length", C.c_uint32), ("data", C.c_void_p)]

drm.drmModeGetResources.restype = C.POINTER(Res)
drm.drmModeGetConnector.restype = C.POINTER(Conn)
drm.drmModeGetProperty.restype = C.POINTER(Prop)
drm.drmModeGetPropertyBlob.restype = C.POINTER(Blob)

TYPES = {10: "DP", 11: "HDMI-A", 14: "eDP", 18: "Writeback"}
fd = os.open(dev, os.O_RDWR | os.O_CLOEXEC)
res = drm.drmModeGetResources(fd)
if not res:
    sys.exit("drmModeGetResources failed")
r = res.contents
for i in range(r.count_connectors):
    c = drm.drmModeGetConnector(fd, r.connectors[i]).contents
    name = f"{TYPES.get(c.connector_type, c.connector_type)}-{c.connector_type_id}"
    if name != want:
        continue
    print(f"{dev} {name} (connector id {c.connector_id}, {'connected' if c.connection == 1 else 'not connected'})")
    for j in range(c.count_props):
        p = drm.drmModeGetProperty(fd, c.props[j]).contents
        pname, val = p.name.decode(), c.prop_values[j]
        if pname == "Colorspace":
            enums = {p.enums[k].value: p.enums[k].name.decode() for k in range(p.count_enums)}
            print(f"  Colorspace: {enums.get(val, val)}")
        elif pname in ("max bpc", "Broadcast RGB", "vrr_capable"):
            print(f"  {pname}: {val}")
        elif pname == "HDR_OUTPUT_METADATA":
            if val == 0:
                print("  HDR_OUTPUT_METADATA: none (blob id 0) -> no HDR infoframe sent")
                continue
            b = drm.drmModeGetPropertyBlob(fd, C.c_uint32(val)).contents
            raw = C.string_at(b.data, b.length)
            print(f"  HDR_OUTPUT_METADATA blob {val}, {b.length} bytes: {raw.hex()}")
            mtype, eotf, smd, *v = struct.unpack_from("<IBB8HHHHH", raw)
            prim = [(v[k] * 0.00002, v[k + 1] * 0.00002) for k in range(0, 8, 2)]
            maxml, minml, maxcll, maxfall = v[8], v[9], v[10], v[11]
            eotfs = {0: "SDR gamma", 1: "HDR gamma", 2: "PQ (ST 2084)", 3: "HLG"}
            print(f"    metadata type {mtype}, EOTF {eotfs.get(eotf, eotf)}, static metadata descriptor {smd}")
            for lbl, (x, y) in zip("RGBW", prim):
                print(f"    {lbl}: ({x:.4f}, {y:.4f})")
            print(f"    max mastering luminance: {maxml} nits")
            print(f"    min mastering luminance: {minml * 0.0001:.4f} nits")
            print(f"    MaxCLL:  {maxcll} nits")
            print(f"    MaxFALL: {maxfall} nits")
