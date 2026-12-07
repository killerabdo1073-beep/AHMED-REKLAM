"""Build index.html from page.template.html, embedding the firmware source (HTML-escaped)."""
import html, pathlib
here = pathlib.Path(__file__).resolve().parent
fw = here.parent / "firmware" / "water_tank_monitor"
page = (here / "page.template.html").read_text(encoding="utf-8")
page = page.replace("{{CONFIG}}", html.escape((fw / "config.h").read_text(encoding="utf-8"), quote=False))
page = page.replace("{{INO}}", html.escape((fw / "water_tank_monitor.ino").read_text(encoding="utf-8"), quote=False))
(here / "index.html").write_text(page, encoding="utf-8")
print("wrote", here / "index.html", len(page), "bytes")
