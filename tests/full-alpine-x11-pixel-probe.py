"""Sample the original Xorg root drawable without creating or drawing a window."""
import argparse
import ctypes as c
import subprocess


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


def probe(lib, wm_stage=False):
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
        def owner(selection):
            atom = intern_atom(display, selection.encode(), 1)
            return selection_owner(display, atom) if atom else 0

        wm = owner(f"WM_S{screen}")
        compositor = owner(f"_NET_WM_CM_S{screen}")
        xfwm_compositor = owner("XFWM4_COMPOSITING_MANAGER")
        print(f"X11_SELECTIONS screen={screen} wm_owner=0x{wm:x} "
              f"compositor_owner=0x{compositor:x} "
              f"xfwm_compositor_owner=0x{xfwm_compositor:x}", flush=True)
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
    parser.add_argument("--wm-stage", action="store_true", help="sample properties without pixel readback")
    args = parser.parse_args()
    result = probe(c.CDLL("libX11.so.6"), wm_stage=args.wm_stage)
    if result is not None:
        w, h, samples, colors, nonblack = result
        print(f"X11_ROOT_DRAWABLE size={w}x{h} samples={samples} "
              f"colors={colors} nonblack={nonblack}", flush=True)
