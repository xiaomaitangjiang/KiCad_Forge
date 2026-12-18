"""Build the static site from a local release snapshot."""
import argparse
from html import escape
from html.parser import HTMLParser
import json
from pathlib import Path
import shutil
from string import Template
from urllib.parse import unquote, urlsplit

if __package__:
    from .app_version import validate_version
    from .pages_release import BASE, stable
else:
    from app_version import validate_version
    from pages_release import BASE, stable

ROOT = Path(__file__).resolve().parents[1]
SITE = ROOT / "site"
SCREENSHOTS = ROOT / "docs/assets/screenshots"
FORMATS = {
    "Windows": [("mingw-x86_64", "exe", "x64 · EXE"), ("mingw-x86_64", "zip", "ZIP 免安装")],
    "macOS": [("macosx-arm64", "dmg", "Apple Silicon"), ("macosx-x86_64", "dmg", "Intel")],
    "Linux": [("linux-x86_64", "deb", "x64 · DEB"), ("linux-x86_64", "tar.gz", "x64 tar.gz")],
}


def packages(release):
    tag = release["tag_name"]
    version = validate_version(tag.removeprefix("v"))
    if not stable(release) or tag != "v" + version:
        raise ValueError("Expected a published stable vX.Y.Z release")

    def asset(name):
        matches = [a for a in release["assets"] if a["name"] == name]
        if len(matches) != 1:
            raise ValueError(f"{tag}: expected one {name}, got {len(matches)}")
        item = matches[0]
        url = item["browser_download_url"]
        if (item["size"] <= 0 or item["state"] != "uploaded"
                or url != f"{BASE}/download/{tag}/{name}"):
            raise ValueError(f"{tag}: invalid asset {name}")
        return url

    groups = {}
    for system, entries in FORMATS.items():
        groups[system] = [(label, asset(f"KiCad_Forge-{platform}-{version}.{ext}"))
                          for platform, ext, label in entries]
    return groups, asset("SHA256SUMS.txt")


def downloads(release):
    if not release:
        return f'<p>暂无正式版。<a href="{BASE}">查看 GitHub Releases</a></p>'
    groups, checksum = packages(release)
    rows = []
    for system, entries in groups.items():
        links = "".join(f'<a href="{url}">{label}</a>' for label, url in entries)
        rows.append(f'<article><h2>{system}</h2>{links}</article>')
    return (f'<div class="systems">{"".join(rows)}</div>'
            f'<div class="actions">下载 {release["tag_name"]} · {escape(release["published_at"][:10])}'
            f' <a href="{checksum}">SHA256 校验文件</a> <a href="releases.html">更新日志</a></div>')


def notes(data):
    rows = ["<h1>更新日志</h1>"]
    for item in data["history"]:
        if not stable(item):
            continue
        url = item["html_url"]
        if not url.startswith(BASE + "/tag/"):
            raise ValueError("Unexpected release link")
        body = escape((item.get("body") or "").strip() or "此版本未附更新说明。")
        rows.append(f'<section><h2><a href="{escape(url)}">{escape(item["tag_name"])}</a></h2>'
                    f'<time>{escape(item["published_at"][:10])}</time><pre>{body}</pre></section>')
    return "".join(rows) + f'<a href="{BASE}">全部历史版本</a>'


def guide(out):
    from markdown_it import MarkdownIt
    md = MarkdownIt("commonmark", {"html": False})
    def image(tokens, idx, options, env):
        token = tokens[idx]
        name = escape(token.attrGet("src"))
        return f'<a href="{name}"><img src="{name}" alt="{escape(token.content)}"></a>'

    md.renderer.rules["image"] = image
    source = ROOT / "docs/user/quick-start.zh-CN.md"
    tokens = md.parse(source.read_text(encoding="utf8"))
    sections = {"library": "添加库", "find": "查找元件", "lcsc": "立创导入", "verify": "检查结果",
                "git": "Git 版本管理", "remote": "远程同步与冲突"}
    toc = "".join(f'<a href="#{key}">{text}</a>' for key, text in sections.items())
    anchors = iter(sections)
    blocks = []
    current = []
    section = step = False
    for token in tokens:
        if token.type == "heading_open" and token.tag in ("h2", "h3"):
            blocks.append(md.renderer.render(current, md.options, {}))
            current = []
            if step:
                blocks.append("</div>")
            step = token.tag == "h3"
            if step:
                blocks.append('<div class="step">')
            else:
                blocks.append("</section>" if section else f'<div class="contents">{toc}</div>')
                blocks.append(f'<section id="{next(anchors)}">')
                section = True
        for child in token.children or []:
            if child.type == "image":
                path = (source.parent / child.attrGet("src")).resolve(strict=True)
                if not path.is_relative_to(SCREENSHOTS.resolve()) or path.suffix != ".png":
                    raise ValueError("Unapproved guide image")
                name = {"main.png": "workbench.png", "setting.png": "settings.png"}.get(path.name, path.name)
                if (out / name).exists() and path.read_bytes() != (out / name).read_bytes():
                    raise ValueError("Conflicting screenshot name")
                shutil.copyfile(path, out / name)
                child.attrSet("src", name)
            if child.type == "link_open":
                href = unquote(child.attrGet("href"))
                if href == "#2-查找已有元件":
                    child.attrSet("href", "#find")
                elif href == "https://xiaomaitangjiang.github.io/KiCad_Forge/#download":
                    child.attrSet("href", "index.html#download")
        current.append(token)
    blocks.append(md.renderer.render(current, md.options, {}))
    if step:
        blocks.append("</div>")
    blocks.append("</section>")
    return "".join(blocks)


class Links(HTMLParser):
    def __init__(self, html):
        super().__init__()
        self.ids = set()
        self.urls = []
        self.feed(html)

    def handle_starttag(self, tag, attrs):
        for key, value in attrs:
            if key == "id":
                self.ids.add(value)
            if key in ("src", "href"):
                self.urls.append(value)


def validate(out):
    pages = {p.name: Links(p.read_text(encoding="utf8")) for p in out.glob("*.html")}
    for name, page in pages.items():
        for url in page.urls:
            link = urlsplit(url)
            if link.scheme == "https" and link.netloc == "github.com":
                continue
            file = link.path or name
            if (link.scheme or link.netloc or "/" in file or "\\" in file
                    or not (out / file).is_file()
                    or link.fragment and (file not in pages or link.fragment not in pages[file].ids)):
                raise ValueError(f"Broken or unsafe link in {name}: {url}")


def build(data, out):
    out.mkdir(parents=True, exist_ok=False)
    layout = Template((SITE / "layout.tmpl").read_text(encoding="utf8"))
    home = Template((SITE / "index.tmpl").read_text(encoding="utf8"))
    shutil.copyfile(ROOT / "resources/icons/app.ico", out / "app.ico")
    shutil.copyfile(SITE / "style.css", out / "style.css")
    shutil.copyfile(SCREENSHOTS / "main.png", out / "workbench.png")
    for filename, title, content in [
        ("index", "KiCad_Forge — KiCad 元件库管理器", home.substitute(downloads=downloads(data["latest"]))),
        ("guide", "快速上手", guide(out)),
        ("releases", "更新日志", notes(data)),
    ]:
        nav = '<a href="index.html#download">下载安装</a>' if filename == "guide" else '<a href="guide.html">快速上手</a>'
        html = layout.substitute(title=title, kind="home" if filename == "index" else "guide",
                                 navigation=nav, content=content)
        (out / (filename + ".html")).write_text(html, encoding="utf8", newline="\n")
    validate(out)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--input", type=Path, default=Path("build/releases.json"))
    parser.add_argument("--output", type=Path, default=Path("build/pages"))
    args = parser.parse_args()
    build(json.loads(args.input.read_text(encoding="utf8")), args.output)
