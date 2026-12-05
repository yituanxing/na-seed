"""Sample Xorg and optionally test rendering in an independent offscreen pixmap."""
import argparse
import ctypes as c
import os
import re
import subprocess
import time


def dump_properties(target, properties):
    try:
        result = subprocess.run(["xprop", *target, *properties],
                                text=True, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, timeout=5)
    except (OSError, subprocess.TimeoutExpired) as exc:
        print(f"X11_PROPERTIES_ERROR target={' '.join(target)}: {exc}", flush=True)
        return
    for line in result.stdout.splitlines():
        print(f"X11_PROPERTIES target={' '.join(target)} {line}", flush=True)
    if result.returncode:
        print(f"X11_PROPERTIES_ERROR target={' '.join(target)} rc={result.returncode}", flush=True)


def query_client_resources(lib, res, display, owner):
    # libXRes returns only the target X client's server resource counts.
    # This is not the number of windows on the whole display and does
    # not acquire the special XComposite overlay window.
    class ResourceType(c.Structure):
        _fields_ = [("atom", c.c_ulong), ("count", c.c_uint)]

    def api(owner_lib, name, result, *args):
        fn = getattr(owner_lib, name)
        fn.restype, fn.argtypes = result, args
        return fn

    ptr, integer, number = c.c_void_p, c.c_int, c.c_ulong
    intp = c.POINTER(integer)
    types = c.POINTER(ResourceType)()
    count = integer()
    extension = api(res, "XResQueryExtension", integer, ptr, intp, intp)
    query = api(res, "XResQueryClientResources", integer, ptr, number,
                intp, c.POINTER(type(types)))
    names = api(lib, "XGetAtomNames", integer, ptr, c.POINTER(number),
                integer, c.POINTER(ptr))
    release = api(lib, "XFree", integer, ptr)
    event, error = integer(), integer()
    if not extension(display, c.byref(event), c.byref(error)):
        return "unsupported", [], 0
    try:
        if not query(display, owner, c.byref(count), c.byref(types)):
            return "query-failed", [], 0
        if count.value < 0 or (count.value and not types):
            return "invalid-reply", [], 0
        n = min(count.value, 32)
        if not n:
            return "ok", [], count.value
        atoms = (number * n)(*(types[i].atom for i in range(n)))
        labels = (ptr * n)()
        try:
            # XGetAtomNames pipelines bounded lookups on the same connection.
            names(display, atoms, n, labels)
            values = []
            for i in range(n):
                name = (c.string_at(labels[i]).decode("ascii", "backslashreplace")
                        if labels[i] else f"atom-{atoms[i]}")
                values.append((name, types[i].count))
            return "ok", values, count.value
        finally:
            for label in labels:
                if label:
                    release(label)
    finally:
        if types:
            release(c.cast(types, ptr))


def compare_offscreen(lib, display, screen, root, get_image, get_pixel, destroy_image):
    """Exercise actual core/XRender paths, never a window or the KMS scanout."""
    ptr, number, integer, uint = c.c_void_p, c.c_ulong, c.c_int, c.c_uint

    def api(source, name, result, *args):
        fn = getattr(source, name)
        fn.restype, fn.argtypes = result, args
        return fn

    class Color(c.Structure):
        _fields_ = [(name, c.c_ushort) for name in ("red", "green", "blue", "alpha")]

    render = c.CDLL("libXrender.so.1")
    depth_of = api(lib, "XDefaultDepth", integer, ptr, integer)
    visual_of = api(lib, "XDefaultVisual", ptr, ptr, integer)
    depth = depth_of(display, screen)
    if depth != 24:
        raise SystemExit(f"X11_OFFSCREEN_STAGE_UNAVAILABLE depth={depth}")
    new_pm = api(lib, "XCreatePixmap", number, ptr, number, uint, uint, uint)
    free_pm = api(lib, "XFreePixmap", integer, ptr, number)
    make_gc = api(lib, "XCreateGC", ptr, ptr, number, number, ptr)
    free_gc = api(lib, "XFreeGC", integer, ptr, ptr)
    foreground = api(lib, "XSetForeground", integer, ptr, ptr, number)
    fill = api(lib, "XFillRectangle", integer, ptr, number, ptr, integer, integer, uint, uint)
    sync = api(lib, "XSync", integer, ptr, integer)
    format_of = api(render, "XRenderFindVisualFormat", ptr, ptr, ptr)
    create_picture = api(render, "XRenderCreatePicture", number, ptr, number, ptr, number, ptr)
    release_picture = api(render, "XRenderFreePicture", None, ptr, number)
    render_fill = api(render, "XRenderFillRectangle", None, ptr, integer, number,
                      c.POINTER(Color), integer, integer, uint, uint)
    ext = api(render, "XRenderQueryExtension", integer, ptr,
              c.POINTER(integer), c.POINTER(integer))
    a, b = integer(), integer()

    def readback(kind, pm):
        print(f"X11_OFFSCREEN_STAGE kind={kind} step=synchronize", flush=True)
        sync(display, 0)
        print(f"X11_OFFSCREEN_STAGE kind={kind} step=readback", flush=True)
        img = get_image(display, pm, 0, 0, 16, 8, number(-1).value, 2)
        if not img:
            print(f"X11_OFFSCREEN_RESULT kind={kind} status=image-unavailable", flush=True)
            return
        try:
            left = get_pixel(img, 4, 4) & 0xffffff
            right = get_pixel(img, 12, 4) & 0xffffff
        finally:
            destroy_image(img)
        # Core and Render use the same screen's native visual. Log actual
        # colors, not fake success; a genuinely different pair is required.
        match = {left, right} == {0xff0000, 0x00ff00}
        print(f"X11_OFFSCREEN_RESULT kind={kind} status={'expected' if match else 'wrong-pixels'} "
              f"left=0x{left:06x} right=0x{right:06x}", flush=True)

    pm = new_pm(display, root, 16, 8, depth)
    if not pm:
        raise SystemExit("X11_OFFSCREEN_STAGE_UNAVAILABLE pixmap")
    try:
        gc = make_gc(display, pm, 0, None)
        if not gc:
            raise SystemExit("X11_OFFSCREEN_STAGE_UNAVAILABLE gc")
        try:
            foreground(display, gc, 0xff0000)
            fill(display, pm, gc, 0, 0, 8, 8)
            foreground(display, gc, 0x00ff00)
            fill(display, pm, gc, 8, 0, 8, 8)
            readback("core", pm)
        finally:
            free_gc(display, gc)
    finally:
        free_pm(display, pm)

    if not ext(display, c.byref(a), c.byref(b)):
        raise SystemExit("X11_OFFSCREEN_STAGE_UNAVAILABLE render-extension")
    fmt = format_of(display, visual_of(display, screen))
    if not fmt:
        raise SystemExit("X11_OFFSCREEN_STAGE_UNAVAILABLE render-visual")
    pm = new_pm(display, root, 16, 8, depth)
    if not pm:
        raise SystemExit("X11_OFFSCREEN_STAGE_UNAVAILABLE render-pixmap")
    try:
        pic = create_picture(display, pm, fmt, 0, None)
        if not pic:
            raise SystemExit("X11_OFFSCREEN_STAGE_UNAVAILABLE render-picture")
        try:
            render_fill(display, 1, pic, c.byref(Color(65535, 0, 0, 65535)), 0, 0, 8, 8)
            render_fill(display, 1, pic, c.byref(Color(0, 65535, 0, 65535)), 8, 0, 8, 8)
            readback("xrender", pm)
        finally:
            release_picture(display, pic)
    finally:
        free_pm(display, pm)


WINDOW_CLASS = re.compile(r'^\s*(0x[0-9a-fA-F]+) .*\("[^"]*" "([^"]*)"\)')
CLIENT_ROLES = {"Thunar": "thunar", "Xfce4-panel": "panel", "Xfdesktop": "desktop"}


def known_clients(tree):
    found = {role: [] for role in CLIENT_ROLES.values()}
    for line in tree.splitlines():
        m = WINDOW_CLASS.match(line)
        if m and m[2] in CLIENT_ROLES:
            role, xid = CLIENT_ROLES[m[2]], int(m[1], 16)
            if xid and xid not in found[role] and len(found[role]) < 3:
                found[role].append(xid)
    return found


def xwininfo(*args):
    result = subprocess.run(["xwininfo", *args], text=True, capture_output=True,
                            timeout=4, env={**os.environ, "LC_ALL": "C"})
    return result.stdout if not result.returncode else ""


def sample_existing_clients(lib, display, get_image, get_pixel, destroy_image):
    """Inspect existing real windows only; don't redirect, map, or paint one."""
    ptr, num, integer = c.c_void_p, c.c_ulong, c.c_int
    class XErrorEvent(c.Structure):
        _fields_ = [("type", c.c_int), ("display", ptr), ("resourceid", num),
                    ("serial", num), ("error_code", c.c_ubyte),
                    ("request_code", c.c_ubyte), ("minor_code", c.c_ubyte)]

    def api(module, name, result, *args):
        fn = getattr(module, name)
        fn.restype, fn.argtypes = result, args
        return fn

    comp = c.CDLL("libXcomposite.so.1")
    ext = api(comp, "XCompositeQueryExtension", integer, ptr,
              c.POINTER(integer), c.POINTER(integer))
    version = api(comp, "XCompositeQueryVersion", integer, ptr,
                  c.POINTER(integer), c.POINTER(integer))
    name_pixmap = api(comp, "XCompositeNameWindowPixmap", num, ptr, num)
    free_pixmap = api(lib, "XFreePixmap", integer, ptr, num)
    sync = api(lib, "XSync", integer, ptr, integer)
    set_error = api(lib, "XSetErrorHandler", ptr, ptr)
    e, r = integer(), integer()
    major, minor = integer(), integer()
    can_name = (ext(display, c.byref(e), c.byref(r)) and
                version(display, c.byref(major), c.byref(minor)) and
                (major.value, minor.value) >= (0, 2))

    tree = xwininfo("-root", "-tree")
    if not tree:
        raise SystemExit("X11_CLIENT_PIXMAP_TREE_UNAVAILABLE")
    errors = []

    @c.CFUNCTYPE(integer, ptr, c.POINTER(XErrorEvent))
    def capture(_display, event):
        er = event.contents
        if len(errors) < 8:
            errors.append((er.error_code, er.request_code, er.minor_code))
        return 0

    prior = set_error(c.cast(capture, ptr))
    try:
        for role, candidates in known_clients(tree).items():
            if not candidates:
                print(f"X11_CLIENT_PIXMAP role={role} status=no-known-window", flush=True)
            for xid in candidates:
                info = xwininfo("-id", f"0x{xid:x}")
                state = re.search(r"Map State:\s+(IsViewable|IsUnviewable|IsUnMapped)", info)
                width = re.search(r"Width:\s+([0-9]+)", info)
                height = re.search(r"Height:\s+([0-9]+)", info)
                label = f"X11_CLIENT_PIXMAP role={role} id=0x{xid:x}"
                if not (state and width and height):
                    print(label + " status=attributes-unavailable", flush=True)
                    continue
                w, h = int(width[1]), int(height[1])
                print(label + f" map={state[1]} geometry={w}x{h}", flush=True)
                if state[1] != "IsViewable" or min(w, h) < 12 or not can_name:
                    continue
                errors.clear()
                pm = name_pixmap(display, xid)
                sync(display, 0)
                if errors or not pm:
                    print(label + f" status=name-rejected errors={errors}", flush=True)
                    continue
                try:
                    pixels = []
                    for row in range(3):
                        for col in range(3):
                            errors.clear()
                            img = get_image(display, pm, (w-8)*col//2, (h-8)*row//2,
                                            8, 8, num(-1).value, 2)
                            if not img:
                                print(label + f" status=readback-failed errors={errors}",
                                      flush=True)
                                break
                            try:
                                pixels.extend(get_pixel(img, x, y) & 0xffffff
                                              for y in range(0, 8, 2) for x in range(0, 8, 2))
                            finally:
                                destroy_image(img)
                        else:
                            continue
                        break
                    if len(pixels) == 144:
                        print(label + f" status=sampled colors={len(set(pixels))} "
                              f"nonblack={sum(x != 0 for x in pixels)} samples=144", flush=True)
                finally:
                    free_pixmap(display, pm)
                    sync(display, 0)
    finally:
        set_error(prior)


def sample_core_roundtrips(lib, display):
    # Read-only core opcode 43: no window, compositor, or pixel operations.
    # Each call waits for a distinct server reply on this independent client.
    focus = c.c_ulong()
    revert = c.c_int()
    get_focus = lib.XGetInputFocus
    get_focus.restype = c.c_int
    get_focus.argtypes = [c.c_void_p, c.POINTER(c.c_ulong), c.POINTER(c.c_int)]
    for sample in range(1, 9):
        started = time.monotonic_ns()
        if not get_focus(display, c.byref(focus), c.byref(revert)):
            raise SystemExit(f"X11_CORE_RPC_UNAVAILABLE sample={sample}")
        elapsed = time.monotonic_ns() - started
        print(f"X11_CORE_RPC sample={sample} start_ms={started // 1000000} "
              f"elapsed_us={elapsed // 1000}", flush=True)


def probe(lib, wm_stage=False, wm_resources=False, require_uncomposited=False,
          require_composited=False, offscreen=False, client_pixmaps=False, core_rtt=False):
    def api(name, result, *args):
        fn = getattr(lib, name)
        fn.restype = result
        fn.argtypes = args
        return fn

    ptr, number, integer = c.c_void_p, c.c_ulong, c.c_int
    open_display = api("XOpenDisplay", ptr, c.c_char_p)
    close_display = api("XCloseDisplay", integer, ptr)
    default_screen = api("XDefaultScreen", integer, ptr)
    root_window = api("XRootWindow", number, ptr, integer)
    width_of = api("XDisplayWidth", integer, ptr, integer)
    height_of = api("XDisplayHeight", integer, ptr, integer)
    intern_atom = api("XInternAtom", number, ptr, c.c_char_p, integer)
    selection_owner = api("XGetSelectionOwner", number, ptr, number)
    get_image = api("XGetImage", ptr, ptr, number, integer, integer,
                    c.c_uint, c.c_uint, number, integer)
    get_pixel = api("XGetPixel", number, ptr, integer, integer)
    destroy_image = api("XDestroyImage", integer, ptr)

    display = open_display(None)
    if not display:
        raise SystemExit("X11_DRAWABLE_UNAVAILABLE: XOpenDisplay")
    try:
        screen = default_screen(display)
        if core_rtt:
            sample_core_roundtrips(lib, display)
            return None
        if client_pixmaps:
            sample_existing_clients(lib, display, get_image, get_pixel, destroy_image)
            return None
        if offscreen:
            compare_offscreen(lib, display, screen, root_window(display, screen),
                              get_image, get_pixel, destroy_image)
            return None
        def owner(selection):
            atom = intern_atom(display, selection.encode(), 1)
            return selection_owner(display, atom) if atom else 0

        wm = owner(f"WM_S{screen}")
        compositor = owner(f"_NET_WM_CM_S{screen}")
        xfwm_compositor = owner("XFWM4_COMPOSITING_MANAGER")
        print(f"X11_SELECTIONS screen={screen} wm_owner=0x{wm:x} "
              f"compositor_owner=0x{compositor:x} "
              f"xfwm_compositor_owner=0x{xfwm_compositor:x}", flush=True)
        if require_uncomposited:
            if not wm or compositor or xfwm_compositor:
                raise SystemExit("ALPINE_COMPOSITOR_OFF_CONTROL_INVALID: expected WM and no compositor")
            print("ALPINE_COMPOSITOR_OFF_SELECTIONS_VERIFIED", flush=True)
            return None
        if require_composited:
            if not wm or compositor != wm:
                raise SystemExit("ALPINE_VBLANK_OFF_CONTROL_INVALID: xfwm is not compositor owner")
            print("ALPINE_VBLANK_OFF_COMPOSITOR_VERIFIED", flush=True)
            return None
        if wm_resources:
            if not wm:
                print("X11_WM_XRES status=no-wm-owner", flush=True)
                return None
            try:
                res = c.CDLL("libXRes.so.1")
            except OSError:
                print("X11_WM_XRES status=library-unavailable", flush=True)
                return None
            status, resources, total = query_client_resources(lib, res, display, wm)
            print(f"X11_WM_XRES owner=0x{wm:x} status={status} "
                  f"total_types={total} sampled_types={len(resources)}", flush=True)
            for name, count in resources:
                print(f"X11_WM_XRES_TYPE name={name!r} count={count}", flush=True)
            return None
        dump_properties(["-root"], ["_NET_SUPPORTED", "_NET_SUPPORTING_WM_CHECK",
                                     "_NET_CURRENT_DESKTOP", "_NET_DESKTOP_GEOMETRY",
                                     "_NET_DESKTOP_VIEWPORT"])
        if wm:
            dump_properties(["-id", f"0x{wm:x}"], ["_NET_WM_NAME", "_NET_SUPPORTING_WM_CHECK"])
        if wm_stage:
            return None
        width, height = width_of(display, screen), height_of(display, screen)
        if not (0 < width <= 4096 and 0 < height <= 2160):
            raise SystemExit(f"X11_DRAWABLE_UNAVAILABLE: dimensions={width}x{height}")
        # Xlib AllPlanes, ZPixmap. Read fixed, small rectangles across the
        # existing desktop. A full-frame reply could stress unrelated IPC.
        samples = []
        rect_w, rect_h = min(width, 32), min(height, 32)
        root = root_window(display, screen)
        for row in range(3):
            for col in range(3):
                image = get_image(display, root,
                                  (width - rect_w) * col // 2,
                                  (height - rect_h) * row // 2,
                                  rect_w, rect_h, number(-1).value, 2)
                if not image:
                    raise SystemExit("X11_DRAWABLE_UNAVAILABLE: XGetImage")
                try:
                    samples.extend(get_pixel(image, x, y) & 0xFFFFFF
                                   for y in range(0, rect_h, 2)
                                   for x in range(0, rect_w, 2))
                finally:
                    destroy_image(image)
        return width, height, len(samples), len(set(samples)), sum(p != 0 for p in samples)
    finally:
        close_display(display)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument("--wm-stage", action="store_true", help="sample properties without pixel readback")
    modes.add_argument("--wm-resources", action="store_true",
                        help="sample X-Resource counts from the existing WM")
    modes.add_argument("--require-uncomposited", action="store_true",
                       help="verify the diagnostic lane has a WM but no compositor owner")
    modes.add_argument("--require-composited", action="store_true",
                       help="verify the vblank comparison still has xfwm as compositor")
    modes.add_argument("--offscreen", action="store_true", help="test factual core/XRender pixmap pixels")
    modes.add_argument("--client-pixmaps", action="store_true", help="inspect genuine existing desktop client pixels")
    modes.add_argument("--core-rtt", action="store_true", help="time eight read-only X11 round trips")
    args = parser.parse_args()
    result = probe(c.CDLL("libX11.so.6"), wm_stage=args.wm_stage,
                   wm_resources=args.wm_resources,
                   require_uncomposited=args.require_uncomposited,
                   require_composited=args.require_composited, offscreen=args.offscreen,
                   client_pixmaps=args.client_pixmaps, core_rtt=args.core_rtt)
    if result is not None:
        w, h, samples, colors, nonblack = result
        print(f"X11_ROOT_DRAWABLE size={w}x{h} samples={samples} "
              f"colors={colors} nonblack={nonblack}", flush=True)
