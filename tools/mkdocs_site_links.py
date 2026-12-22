# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
"""MkDocs hook: keep links between documentation pages on the site.

The source-links plugin turns every ``../`` link into a repository URL, including links
from one page of docs/ to another. This hook runs before it and rewrites a ``../`` link
whose target is a file MkDocs builds (a page or another file under docs/) to a docs-root
path (``/hardware/3d.md``). MkDocs resolves those (validation.links.absolute_links:
relative_to_docs), checks them in strict mode and emits ordinary site links. Links that
leave docs/, or point at a directory or an excluded file, are left for source-links.
Links in fenced code blocks and inline code spans are not changed.

It turns GitHub alerts (a blockquote at the start of a line that opens with ``[!NOTE]``,
``[!TIP]``, ``[!IMPORTANT]``, ``[!WARNING]`` or ``[!CAUTION]``) into the admonitions of
Python-Markdown's ``admonition`` extension, so one source renders as a coloured callout
both on GitHub and on the site.

It lets the boxes of a Mermaid flowchart grow with their labels: Mermaid's own limit of 200
pixels cuts a longer label at the box's edge on the site.

It also serves the project's logo from assets/logo, the cube as the favicon and in the header
and the wordmark at the top of the home page, so the source of truth stays in assets/logo
without a copy under docs/.

It serves the licence texts of the fonts and scripts the site ships (assets/licences and the
Apache 2.0 text of LICENSES/) under licences/, and leaves out the theme's search files for other
languages, which an English site never loads.
"""

import re
from pathlib import Path

from mkdocs.plugins import event_priority
from mkdocs.structure.files import File

# A fence line, after any blockquote markers: the fence run and what follows it.
_FENCE = re.compile(r"^(?:\s{0,3}>)*\s{0,3}(`{3,}|~{3,})(.*)$")
_CODE_SPAN = re.compile(r"(`+)(?:.+?)\1")
_INLINE = re.compile(r"(\]\()(\.\./[^)\s#]+)(#[^)\s]*)?")
_REF_DEF = re.compile(r"^(\s{0,3}\[[^\]]+\]:\s*)(\.\./\S+?)(#\S*)?(\s|$)")
_ALERT = re.compile(r"^> ?\[!(NOTE|TIP|IMPORTANT|WARNING|CAUTION)\]\s*$")
# GitHub alert type -> Material admonition type of the same colour.
_ADMONITION = {
    "NOTE": "note",
    "TIP": "tip",
    "IMPORTANT": "info",
    "WARNING": "warning",
    "CAUTION": "danger",
}
_MERMAID_INIT = '%%{init: {"flowchart": {"wrappingWidth": 480}}}%%'
# Site path -> its source.
_LOGO = {
    "assets/favicon.svg": "assets/logo/poulsback-cube-color-outline-black.svg",
    "assets/wordmark.svg": "assets/logo/poulsback-terminal-dark-crisp.svg",
}
_OTHER_LANGUAGES = "assets/javascripts/lunr/"
_WORDMARK = "![poulsback: the pulse is back](assets/wordmark.svg){ .pb-wordmark }\n\n"


def on_files(files, config):
    repo = Path(config["config_file_path"]).resolve().parent
    for uri, src in _LOGO.items():
        files.append(File.generated(config, uri, abs_src_path=str(repo / src)))
    for path in (
        *sorted((repo / "assets/licences").glob("*.txt")),
        repo / "LICENSES/Apache-2.0.txt",
    ):
        files.append(File.generated(config, f"licences/{path.name}", abs_src_path=str(path)))
    for file in [file for file in files if file.src_uri.startswith(_OTHER_LANGUAGES)]:
        files.remove(file)
    return files


def _docs_path(page_dir, docs, files, target):
    """The docs-root path of a ``../`` target that MkDocs builds, else None."""
    resolved = (page_dir / target).resolve()
    try:
        rel = resolved.relative_to(docs).as_posix()
    except ValueError:
        return None
    if not resolved.is_file() or files.get_file_from_path(rel) is None:
        return None
    return "/" + rel


def _outside_code_spans(line, rewrite):
    """Apply ``rewrite`` to the parts of ``line`` outside inline code spans."""
    out, last = [], 0
    for span in _CODE_SPAN.finditer(line):
        out.append(rewrite(line[last : span.start()]))
        out.append(span.group(0))
        last = span.end()
    out.append(rewrite(line[last:]))
    return "".join(out)


@event_priority(50)
def on_page_markdown(markdown, page, config, files):
    if page.file.abs_src_path is None:
        return markdown
    docs = Path(config["docs_dir"]).resolve()
    page_dir = Path(page.file.abs_src_path).resolve().parent

    def inline(m):
        new = _docs_path(page_dir, docs, files, m.group(2))
        if new is None:
            return m.group(0)
        return m.group(1) + new + (m.group(3) or "")

    def ref_def(m):
        new = _docs_path(page_dir, docs, files, m.group(2))
        if new is None:
            return m.group(0)
        return m.group(1) + new + (m.group(3) or "") + m.group(4)

    def rewrite(text):
        return _REF_DEF.sub(ref_def, _INLINE.sub(inline, text))

    out, fence, alert = [], None, False
    for line in markdown.split("\n"):
        opener = _ALERT.match(line) if fence is None and not alert else None
        mark = _FENCE.match(line)
        opened = fence is None and mark
        if opened:
            fence = mark.group(1)
        elif fence is not None:
            # A closing fence uses the opening character, is at least as long, and has
            # nothing after it (an info string only opens a fence).
            if mark and mark.group(1)[0] == fence[0] and len(mark.group(1)) >= len(fence):
                if not mark.group(2).strip():
                    fence = None
        else:
            line = _outside_code_spans(line, rewrite)
        if opener:
            kind = opener.group(1)
            line = f'!!! {_ADMONITION[kind]} "{kind.capitalize()}"'
            alert = True
        elif alert and line.startswith(">"):
            # The quote's body becomes the admonition's indented body.
            body = line[1:].removeprefix(" ")
            line = "    " + body if body.strip() else ""
        else:
            alert = False
        out.append(line)
        if opened and mark.group(2).strip() == "mermaid":
            out.append(_MERMAID_INIT)
    return (_WORDMARK if page.is_homepage else "") + "\n".join(out)
