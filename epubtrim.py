#!/usr/bin/env python3
"""epubtrim.py — Simplify large EPUB 2/3 books into minimal, fast-loading EPUB 2 files
for NugBook on Nugget Linux (nugdesk).

Strips images, embedded fonts, CSS, scripts, SVG, audio/video, and attribute bloat
while preserving:
  - Book metadata (title, author, language, identifier)
  - Exact spine reading order
  - Table of Contents (toc.ncx)
  - Clean semantic HTML (h1-h3, p, br, hr, b, i, blockquote, li)
  - Heading image alt-text (e.g. <h1 ...><img alt="Chapter 1"/></h1> -> <h1>Chapter 1</h1>)
  - Automatic splitting of oversized chapters so each chapter fits easily in 68k RAM.

Zero third-party dependencies (Python 3 standard library only).
"""

import argparse
import html
from html.parser import HTMLParser
import os
import posixpath
import re
import sys
import unicodedata
import urllib.parse
import xml.etree.ElementTree as ET
import zipfile


# Common Unicode typography -> clean ASCII replacements (for --ascii mode)
UNICODE_MAP = {
    "\u2018": "'",   # left single quote
    "\u2019": "'",   # right single quote
    "\u201a": "'",   # single low-9 quote
    "\u201b": "'",
    "\u201c": '"',   # left double quote
    "\u201d": '"',   # right double quote
    "\u201e": '"',   # double low-9 quote
    "\u201f": '"',
    "\u00ab": '"',   # guillemets
    "\u00bb": '"',
    "\u2013": "-",   # en-dash
    "\u2014": "--",  # em-dash
    "\u2015": "--",  # horizontal bar
    "\u2212": "-",   # minus sign
    "\u2026": "...", # ellipsis
    "\u00a0": " ",   # nbsp
    "\u2002": " ",   # en space
    "\u2003": " ",   # em space
    "\u2009": " ",   # thin space
    "\u200a": " ",
    "\u200b": "",    # zero-width space
    "\ufeff": "",    # BOM
    "\u00ad": "",    # soft hyphen
    "\u2022": "*",   # bullet
    "\u00b7": "*",   # middle dot
    "\u266a": "~",   # eighth note (Project Hail Mary!)
    "\u266b": "~",   # beamed eighth notes
    "\u266c": "~",
    "\u00d7": "x",   # multiplication sign
    "\u00f7": "/",   # division sign
    "\u00b0": " deg",# degree
    "\u00a9": "(c)", # copyright
    "\u00ae": "(R)", # registered
    "\u2122": "(TM)",# trademark
    "\u00bc": "1/4",
    "\u00bd": "1/2",
    "\u00be": "3/4",
}


def to_ascii(text: str) -> str:
    out = []
    for ch in text:
        if ord(ch) < 128:
            out.append(ch)
        elif ch in UNICODE_MAP:
            out.append(UNICODE_MAP[ch])
        else:
            decomp = unicodedata.normalize("NFKD", ch)
            ascii_part = "".join(c for c in decomp if ord(c) < 128)
            out.append(ascii_part if ascii_part else "")
    return "".join(out)


def clean_text(text: str, force_ascii: bool = False) -> str:
    # Normalize non-breaking / exotic spaces even in UTF-8 mode
    text = text.replace("\u00a0", " ").replace("\ufeff", "").replace("\u00ad", "")
    text = text.replace("\u200b", "")
    if force_ascii:
        text = to_ascii(text)
    return text


def xml_escape(s: str) -> str:
    return (
        s.replace("&", "&amp;")
        .replace("<", "&lt;")
        .replace(">", "&gt;")
        .replace('"', "&quot;")
    )


def strip_ns(tag: str) -> str:
    if "}" in tag:
        return tag.split("}", 1)[1]
    return tag


def norm_zip_path(base_dir: str, href: str) -> str:
    href = href.split("#", 1)[0]
    href = urllib.parse.unquote(href)
    if not href:
        return ""
    if base_dir:
        joined = posixpath.join(base_dir, href)
    else:
        joined = href
    return posixpath.normpath(joined).lstrip("/")


class ChapterCleaner(HTMLParser):
    """Converts messy EPUB XHTML into minimal clean semantic blocks."""

    SKIP_TAGS = {"head", "script", "style", "svg", "audio", "video", "noscript", "nav"}
    HEADING_TAGS = {"h1", "h2", "h3", "h4", "h5", "h6"}
    BLOCK_TAGS = {"p", "div", "blockquote", "li", "pre", "tr", "dt", "dd"}

    def __init__(self, force_ascii: bool = False):
        super().__init__(convert_charrefs=True)
        self.force_ascii = force_ascii
        self.skip_depth = 0
        self.in_body = False
        self.saw_body = False

        self.heading_tag = None
        self.quote_depth = 0
        self.bold_depth = 0
        self.italic_depth = 0

        # List of blocks: (tag, html_inner_str)
        # tag in {"h1", "h2", "h3", "p", "blockquote", "li", "hr"}
        self.blocks = []
        self.cur_tag = None
        self.cur_parts = []
        self.cur_bold = False
        self.cur_italic = False

    def _close_inline(self):
        if self.cur_italic:
            self.cur_parts.append("</i>")
            self.cur_italic = False
        if self.cur_bold:
            self.cur_parts.append("</b>")
            self.cur_bold = False

    def _sync_inline(self):
        want_b = self.bold_depth > 0
        want_i = self.italic_depth > 0
        if want_b == self.cur_bold and want_i == self.cur_italic:
            return
        self._close_inline()
        if want_b:
            self.cur_parts.append("<b>")
            self.cur_bold = True
        if want_i:
            self.cur_parts.append("<i>")
            self.cur_italic = True

    def _flush_block(self):
        if not self.cur_parts:
            self.cur_tag = None
            return
        self._close_inline()
        raw = "".join(self.cur_parts)
        self.cur_parts = []
        tag = self.cur_tag or ("blockquote" if self.quote_depth > 0 else "p")
        self.cur_tag = None

        # Collapse runs of whitespace outside tags
        raw = re.sub(r"[ \t\r\n]+", " ", raw).strip()
        # Drop empty inline tags like <i></i> or <b> </b>
        raw = re.sub(r"<(b|i)>\s*</\1>", " ", raw)
        raw = re.sub(r"[ \t\r\n]+", " ", raw).strip()
        # Strip leading/trailing <br/>
        raw = re.sub(r"^(?:<br/>\s*)+", "", raw)
        raw = re.sub(r"(?:\s*<br/>)+$", "", raw)

        # Check if there is any visible text left
        visible = re.sub(r"<[^>]+>", "", raw).strip()
        if visible:
            self.blocks.append((tag, raw))

    def _start_block(self, tag: str):
        self._flush_block()
        self.cur_tag = tag

    def handle_starttag(self, tag, attrs):
        tag = tag.lower()
        attr_map = {k.lower(): (v or "") for k, v in attrs}

        if tag == "body":
            self.in_body = True
            self.saw_body = True
            return

        if tag in self.SKIP_TAGS:
            self.skip_depth += 1
            return

        if self.skip_depth > 0:
            return

        if tag in self.HEADING_TAGS:
            mapped = tag if tag in ("h1", "h2", "h3") else "h3"
            self.heading_tag = mapped
            self._start_block(mapped)
        elif tag == "blockquote":
            self._flush_block()
            self.quote_depth += 1
        elif tag == "li":
            self._start_block("li")
        elif tag in ("p", "pre", "tr", "dt", "dd"):
            self._start_block("blockquote" if self.quote_depth > 0 else "p")
        elif tag == "div":
            # Flush on div boundaries so div-based paragraphs don't merge
            self._flush_block()
        elif tag == "hr":
            self._flush_block()
            self.blocks.append(("hr", ""))
        elif tag == "br":
            if self.cur_parts:
                self._close_inline()
                self.cur_parts.append("<br/>")
        elif tag in ("b", "strong"):
            self.bold_depth += 1
        elif tag in ("i", "em", "cite"):
            self.italic_depth += 1
        elif tag == "img":
            # Preserve meaningful alt text when inside a heading (e.g. Project Hail Mary chapter titles)
            alt = clean_text(attr_map.get("alt", ""), self.force_ascii).strip()
            if alt and self.heading_tag:
                if alt.lower() not in ("image", "illustration", "cover", "logo"):
                    self._append_text(alt)

    def handle_endtag(self, tag):
        tag = tag.lower()
        if tag == "body":
            self._flush_block()
            self.in_body = False
            return

        if tag in self.SKIP_TAGS:
            if self.skip_depth > 0:
                self.skip_depth -= 1
            return

        if self.skip_depth > 0:
            return

        if tag in self.HEADING_TAGS:
            self._flush_block()
            self.heading_tag = None
        elif tag == "blockquote":
            self._flush_block()
            if self.quote_depth > 0:
                self.quote_depth -= 1
        elif tag in ("p", "li", "pre", "tr", "dt", "dd", "div"):
            self._flush_block()
        elif tag in ("b", "strong"):
            if self.bold_depth > 0:
                self.bold_depth -= 1
        elif tag in ("i", "em", "cite"):
            if self.italic_depth > 0:
                self.italic_depth -= 1

    def _append_text(self, text: str):
        if not text:
            return
        if self.cur_tag is None:
            self.cur_tag = self.heading_tag or ("blockquote" if self.quote_depth > 0 else "p")
        self._sync_inline()
        self.cur_parts.append(xml_escape(text))

    def handle_data(self, data):
        if self.skip_depth > 0:
            return
        if self.saw_body and not self.in_body:
            return
        text = clean_text(data, self.force_ascii)
        if not text:
            return
        # Ignore pure whitespace between block elements
        if not self.cur_parts and not text.strip():
            return
        self._append_text(text)

    def finish(self):
        self._flush_block()
        return self.blocks


def render_chapter_xhtml(title: str, blocks: list) -> bytes:
    lines = [
        '<?xml version="1.0" encoding="utf-8"?>',
        '<html xmlns="http://www.w3.org/1999/xhtml">',
        f"<head><title>{xml_escape(title)}</title></head>",
        "<body>",
    ]
    for tag, inner in blocks:
        if tag == "hr":
            lines.append("<hr/>")
        else:
            lines.append(f"<{tag}>{inner}</{tag}>")
    lines.append("</body></html>")
    return ("\n".join(lines) + "\n").encode("utf-8")


def split_blocks(title: str, blocks: list, max_bytes: int) -> list:
    """Split a chapter's blocks into chunks each <= max_bytes of rendered XHTML."""
    if not blocks:
        return []
    full = render_chapter_xhtml(title, blocks)
    if len(full) <= max_bytes:
        return [(title, full)]

    chunks = []
    cur = []
    overhead = 180 + len(title.encode("utf-8"))
    cur_len = overhead
    part = 1
    for blk in blocks:
        tag, inner = blk
        blk_len = (6 if tag == "hr" else (2 * len(tag) + 6 + len(inner.encode("utf-8"))))
        if cur and cur_len + blk_len > max_bytes:
            part_title = title if part == 1 else f"{title} (Part {part})"
            chunks.append((part_title, render_chapter_xhtml(part_title, cur)))
            part += 1
            cur = [blk]
            cur_len = overhead + blk_len
        else:
            cur.append(blk)
            cur_len += blk_len
    if cur:
        part_title = title if part == 1 else f"{title} (Part {part})"
        chunks.append((part_title, render_chapter_xhtml(part_title, cur)))
    return chunks


def parse_ncx_toc(zf: zipfile.ZipFile, ncx_path: str) -> dict:
    """Return mapping of normalized zip path -> TOC label from an EPUB 2 .ncx."""
    toc = {}
    if not ncx_path or ncx_path not in zf.namelist():
        return toc
    base_dir = posixpath.dirname(ncx_path)
    try:
        root = ET.fromstring(zf.read(ncx_path))
    except ET.ParseError:
        return toc
    for np in root.iter():
        if strip_ns(np.tag) != "navPoint":
            continue
        label = ""
        src = ""
        for child in np:
            cname = strip_ns(child.tag)
            if cname == "navLabel":
                for sub in child.iter():
                    if strip_ns(sub.tag) == "text" and sub.text:
                        label = sub.text.strip()
                        break
            elif cname == "content":
                src = child.attrib.get("src", "")
        if label and src:
            target = norm_zip_path(base_dir, src)
            if target and target not in toc:
                toc[target] = label
    return toc


def parse_nav_toc(zf: zipfile.ZipFile, nav_path: str) -> dict:
    """Return mapping of normalized zip path -> TOC label from an EPUB 3 nav document."""
    toc = {}
    if not nav_path or nav_path not in zf.namelist():
        return toc
    base_dir = posixpath.dirname(nav_path)
    try:
        raw = zf.read(nav_path).decode("utf-8", "replace")
    except Exception:
        return toc
    # Simple regex extraction of <a href="...">Label</a> inside nav
    for m in re.finditer(r'<a[^>]+href=["\']([^"\']+)["\'][^>]*>(.*?)</a>', raw, re.I | re.S):
        href = m.group(1)
        label = html.unescape(re.sub(r"<[^>]+>", "", m.group(2))).strip()
        label = re.sub(r"\s+", " ", label)
        target = norm_zip_path(base_dir, href)
        if label and target and target not in toc:
            toc[target] = label
    return toc


def trim_epub(
    in_path: str,
    out_path: str,
    max_chapter_kb: int = 48,
    force_ascii: bool = False,
    store_only: bool = False,
):
    in_size = os.path.getsize(in_path)
    with zipfile.ZipFile(in_path, "r") as zf:
        names = set(zf.namelist())
        if "META-INF/container.xml" not in names:
            raise ValueError("Missing META-INF/container.xml (not a valid EPUB)")

        # 1. Locate OPF
        croot = ET.fromstring(zf.read("META-INF/container.xml"))
        opf_path = None
        for el in croot.iter():
            if strip_ns(el.tag) == "rootfile":
                opf_path = el.attrib.get("full-path")
                if opf_path:
                    break
        if not opf_path or opf_path not in names:
            raise ValueError(f"OPF file not found in archive: {opf_path}")

        opf_dir = posixpath.dirname(opf_path)
        opf_root = ET.fromstring(zf.read(opf_path))

        # 2. Extract metadata
        title = ""
        author = ""
        language = "en"
        identifier = "urn:uuid:nugbook-trimmed"

        for el in opf_root.iter():
            t = strip_ns(el.tag)
            txt = (el.text or "").strip()
            if not txt:
                continue
            if t == "title" and not title:
                title = txt
            elif t == "creator" and not author:
                author = txt.rstrip(";").strip()
            elif t == "language":
                language = txt
            elif t == "identifier" and identifier == "urn:uuid:nugbook-trimmed":
                identifier = txt

        if not title:
            title = os.path.splitext(os.path.basename(in_path))[0]
        if not author:
            author = "Unknown"

        title = clean_text(title, force_ascii)
        author = clean_text(author, force_ascii)

        # 3. Manifest & Spine
        manifest = {}  # id -> (full_path, media_type, properties)
        ncx_path = None
        nav_path = None
        spine_ids = []

        for el in opf_root.iter():
            t = strip_ns(el.tag)
            if t == "item":
                iid = el.attrib.get("id", "")
                href = el.attrib.get("href", "")
                mtype = el.attrib.get("media-type", "")
                props = el.attrib.get("properties", "")
                full = norm_zip_path(opf_dir, href)
                manifest[iid] = (full, mtype, props)
                if mtype == "application/x-dtbncx+xml" and not ncx_path:
                    ncx_path = full
                if "nav" in props.split() and not nav_path:
                    nav_path = full
            elif t == "spine":
                toc_id = el.attrib.get("toc", "")
                if toc_id and toc_id in manifest:
                    ncx_path = manifest[toc_id][0]
            elif t == "itemref":
                idref = el.attrib.get("idref", "")
                if idref:
                    spine_ids.append(idref)

        # 4. TOC labels
        toc_map = {}
        if ncx_path:
            toc_map.update(parse_ncx_toc(zf, ncx_path))
        if nav_path:
            for k, v in parse_nav_toc(zf, nav_path).items():
                toc_map.setdefault(k, v)

        # 5. Clean each spine chapter
        max_bytes = max_chapter_kb * 1024
        out_chapters = []  # list of (filename, label, xhtml_bytes)
        ch_num = 0

        for idref in spine_ids:
            if idref not in manifest:
                continue
            src_path, mtype, _ = manifest[idref]
            if src_path not in names:
                continue
            if "html" not in mtype and not src_path.lower().endswith((".xhtml", ".html", ".htm")):
                continue

            raw_html = zf.read(src_path).decode("utf-8", "replace")
            cleaner = ChapterCleaner(force_ascii=force_ascii)
            cleaner.feed(raw_html)
            cleaner.close()
            blocks = cleaner.finish()

            if not blocks:
                continue

            # Determine chapter label: TOC > first heading > fallback
            label = toc_map.get(src_path, "")
            if not label:
                for btag, binner in blocks:
                    if btag in ("h1", "h2", "h3"):
                        label = html.unescape(re.sub(r"<[^>]+>", "", binner)).strip()
                        break
            if not label:
                label = f"Section {ch_num + 1}"
            label = clean_text(label, force_ascii)
            if len(label) > 80:
                label = label[:77] + "..."

            chunks = split_blocks(label, blocks, max_bytes)
            for chunk_label, xhtml_bytes in chunks:
                ch_num += 1
                fname = f"ch{ch_num:03d}.xhtml"
                out_chapters.append((fname, chunk_label, xhtml_bytes))

        if not out_chapters:
            raise ValueError("No readable text chapters found in EPUB")

        # 6. Build minimal EPUB 2 metadata files
        container_xml = (
            '<?xml version="1.0" encoding="utf-8"?>\n'
            '<container version="1.0" xmlns="urn:oasis:names:tc:opendocument:xmlns:container">\n'
            '  <rootfiles>\n'
            '    <rootfile full-path="content.opf" media-type="application/oebps-package+xml"/>\n'
            '  </rootfiles>\n'
            '</container>\n'
        ).encode("utf-8")

        manifest_lines = [
            '    <item id="ncx" href="toc.ncx" media-type="application/x-dtbncx+xml"/>'
        ]
        spine_lines = []
        nav_points = []
        for idx, (fname, label, _) in enumerate(out_chapters, 1):
            cid = f"ch{idx:03d}"
            manifest_lines.append(
                f'    <item id="{cid}" href="{fname}" media-type="application/xhtml+xml"/>'
            )
            spine_lines.append(f'    <itemref idref="{cid}"/>')
            nav_points.append(
                f'    <navPoint id="np{idx}" playOrder="{idx}">\n'
                f'      <navLabel><text>{xml_escape(label)}</text></navLabel>\n'
                f'      <content src="{fname}"/>\n'
                f'    </navPoint>'
            )

        content_opf = (
            '<?xml version="1.0" encoding="utf-8"?>\n'
            '<package xmlns="http://www.idpf.org/2007/opf" version="2.0" unique-identifier="uid">\n'
            '  <metadata xmlns:dc="http://purl.org/dc/elements/1.1/">\n'
            f'    <dc:title>{xml_escape(title)}</dc:title>\n'
            f'    <dc:creator>{xml_escape(author)}</dc:creator>\n'
            f'    <dc:language>{xml_escape(language)}</dc:language>\n'
            f'    <dc:identifier id="uid">{xml_escape(identifier)}</dc:identifier>\n'
            '  </metadata>\n'
            '  <manifest>\n'
            + "\n".join(manifest_lines)
            + '\n  </manifest>\n'
            '  <spine toc="ncx">\n'
            + "\n".join(spine_lines)
            + '\n  </spine>\n'
            '</package>\n'
        ).encode("utf-8")

        toc_ncx = (
            '<?xml version="1.0" encoding="utf-8"?>\n'
            '<ncx xmlns="http://www.daisy.org/z3986/2005/ncx/" version="2005-1">\n'
            '  <head>\n'
            f'    <meta name="dtb:uid" content="{xml_escape(identifier)}"/>\n'
            '    <meta name="dtb:depth" content="1"/>\n'
            '  </head>\n'
            f'  <docTitle><text>{xml_escape(title)}</text></docTitle>\n'
            '  <navMap>\n'
            + "\n".join(nav_points)
            + '\n  </navMap>\n'
            '</ncx>\n'
        ).encode("utf-8")

        # 7. Write output EPUB zip
        comp = zipfile.ZIP_STORED if store_only else zipfile.ZIP_DEFLATED
        with zipfile.ZipFile(out_path, "w") as oz:
            # EPUB spec: mimetype must be first entry and uncompressed
            mi = zipfile.ZipInfo("mimetype")
            mi.compress_type = zipfile.ZIP_STORED
            oz.writestr(mi, b"application/epub+zip")

            oz.writestr("META-INF/container.xml", container_xml, compress_type=comp)
            oz.writestr("content.opf", content_opf, compress_type=comp)
            oz.writestr("toc.ncx", toc_ncx, compress_type=comp)
            for fname, _, xhtml_bytes in out_chapters:
                oz.writestr(fname, xhtml_bytes, compress_type=comp)

    out_size = os.path.getsize(out_path)
    max_ch = max(len(b) for _, _, b in out_chapters)
    total_raw = sum(len(b) for _, _, b in out_chapters)
    return {
        "title": title,
        "author": author,
        "in_size": in_size,
        "out_size": out_size,
        "chapters": len(out_chapters),
        "max_chapter_bytes": max_ch,
        "total_raw_bytes": total_raw,
        "toc": [(f, l, len(b)) for f, l, b in out_chapters],
    }


def main():
    ap = argparse.ArgumentParser(
        description="Trim large EPUB files down to minimal EPUB 2 for NugBook (Nugget Linux)."
    )
    ap.add_argument("input", help="Input .epub file")
    ap.add_argument("output", nargs="?", help="Output .epub file (default: <name>_trimmed.epub)")
    ap.add_argument(
        "--max-chapter-kb",
        type=int,
        default=48,
        help="Split chapters larger than this many KB uncompressed (default: 48)",
    )
    ap.add_argument(
        "--ascii",
        action="store_true",
        help="Transliterate Unicode punctuation/accents to plain ASCII",
    )
    ap.add_argument(
        "--store",
        action="store_true",
        help="Store entries uncompressed (larger file, instant chapter loads)",
    )
    ap.add_argument(
        "--stats",
        action="store_true",
        help="Print per-chapter size breakdown",
    )
    args = ap.parse_args()

    if not os.path.isfile(args.input):
        sys.exit(f"epubtrim: {args.input}: file not found")

    out_path = args.output
    if not out_path:
        base, ext = os.path.splitext(args.input)
        out_path = f"{base}_trimmed{ext or '.epub'}"

    info = trim_epub(
        args.input,
        out_path,
        max_chapter_kb=args.max_chapter_kb,
        force_ascii=args.ascii,
        store_only=args.store,
    )

    pct = (1.0 - info["out_size"] / info["in_size"]) * 100.0 if info["in_size"] else 0.0
    print(f"Title:    {info['title']}")
    print(f"Author:   {info['author']}")
    print(f"Chapters: {info['chapters']} (max {info['max_chapter_bytes']:,} bytes uncompressed)")
    print(
        f"Size:     {info['in_size']:,} -> {info['out_size']:,} bytes "
        f"({pct:.1f}% reduction)"
    )
    print(f"Wrote:    {out_path}")

    if args.stats:
        print("\nChapters:")
        for fname, label, sz in info["toc"]:
            print(f"  {fname}  {sz:6d} B  {label}")


if __name__ == "__main__":
    main()
