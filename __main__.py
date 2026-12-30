import json
from pathlib import Path
import sys
from zipfile import ZipFile
import settings


def version():
    archive = getattr(__loader__, "archive", None)
    if archive:
        with ZipFile(archive) as bundle:
            return bundle.read("VERSION").decode("ascii").strip()
    return Path(__file__).with_name("VERSION").read_text(encoding="ascii").strip()


def main():
    args = sys.argv[1:]
    if args == ["--version"]:
        print("FrameOBlack", version())
        return
    if args == ["dashboard"]:
        import dashboard
        return dashboard.main()
    if args == ["worker"]:
        import worker
        return worker.run()
    if args == ["restore"]:
        from bridge import Bridge
        from backlight import Backlight
        try:
            Backlight().restore()
        finally:
            Bridge().close()
        return
    if args in (["on"], ["off"]):
        settings.write_config(args == ["on"], settings.read_config()["strength"])
    elif len(args) == 2 and args[0] == "strength":
        settings.write_config(settings.read_config()["enabled"], int(args[1]))
    elif args != ["status"]:
        raise SystemExit("usage: adaptive-contrast.pyz --version|dashboard|worker|status|on|off|strength 0..100|restore")
    print(json.dumps(dict(version=version(), language=settings.read_language(),
                          config=settings.read_config(), live=settings.read_status()), indent=2))


if __name__ == "__main__":
    raise SystemExit(main())
