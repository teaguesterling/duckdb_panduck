#!/usr/bin/env python3
"""Build epub_code_figures.epub -- code blocks whose text sits in child elements, code
language classes, and images outside a text block.

Three EPUB reader fixes read this one book:

  * code text: <pre><code><span>..</span></code></pre> is pandoc's highlighted listing; the
    text sits in the spans, so the reader gave NULL (or only the first text node)
  * code language: the class of <pre> or <code>, `language-xxx` (HTML5) or `sourceCode xxx`
    (pandoc)
  * images: <figure><img><figcaption>, a bare <img> in <body> or <div>, two images in one
    figure, an <img> with no alt, and an SVG <image>

Chapter 1 is code. Chapter 2 is images. The first two listings in chapter 1 are the markup
that pandoc 3.1.3 writes for a fenced block (copied from its EPUB3 output).

Regenerate with: python3 test/fixtures/make_epub_code_figures_epub.py
"""

import zipfile
from pathlib import Path

OUT = Path(__file__).resolve().parent / "epub_code_figures.epub"

CONTAINER = """<?xml version="1.0" encoding="UTF-8"?>
<container version="1.0" xmlns="urn:oasis:names:tc:opendocument:xmlns:container">
  <rootfiles>
    <rootfile full-path="OEBPS/book.opf" media-type="application/oebps-package+xml"/>
  </rootfiles>
</container>
"""

OPF = """<?xml version="1.0" encoding="UTF-8"?>
<package version="3.0" xmlns="http://www.idpf.org/2007/opf" unique-identifier="id">
  <metadata xmlns:dc="http://purl.org/dc/elements/1.1/">
    <dc:identifier id="id">urn:uuid:panduck-epub-code-figures</dc:identifier>
    <dc:title>Code and figures</dc:title>
    <dc:language>en</dc:language>
  </metadata>
  <manifest>
    <item id="c1" href="text/ch1.xhtml" media-type="application/xhtml+xml"/>
    <item id="c2" href="text/ch2.xhtml" media-type="application/xhtml+xml"/>
  </manifest>
  <spine>
    <itemref idref="c1"/>
    <itemref idref="c2"/>
  </spine>
</package>
"""

CH1 = """<?xml version="1.0" encoding="UTF-8"?>
<html xmlns="http://www.w3.org/1999/xhtml">
<head><title>Code</title></head>
<body>
<h1 id="code">Code</h1>
<p>Before the code.</p>
<div class="sourceCode" id="cb1"><pre class="sourceCode python"><code class="sourceCode python"><span id="cb1-1"><a href="#cb1-1" aria-hidden="true" tabindex="-1"></a><span class="kw">def</span> f():</span>
<span id="cb1-2"><a href="#cb1-2" aria-hidden="true" tabindex="-1"></a>    <span class="cf">return</span> <span class="dv">1</span></span></code></pre></div>
<div class="sourceCode" id="cb2"><pre class="sourceCode numberSource c numberLines"><code class="sourceCode c"><span id="cb2-1"><a href="#cb2-1"></a><span class="dt">int</span> x<span class="op">;</span></span></code></pre></div>
<pre><code class="language-rust"><span>fn main() {}</span>
<span>// end</span></code></pre>
<pre class="language-sql"><code>SELECT 1;</code></pre>
<pre><code>plain code</code></pre>
<pre class="highlight"><code class="highlight">no language here</code></pre>
<pre class="sourceCode"><code class="sourceCode">sourceCode alone</code></pre>
<pre>old style
  kept</pre>
<pre>mixed <b>bold</b> text<br/>after break</pre>
<p>After the code.</p>
</body>
</html>
"""

CH2 = """<?xml version="1.0" encoding="UTF-8"?>
<html xmlns="http://www.w3.org/1999/xhtml">
<head><title>Images</title></head>
<body>
<h1 id="images">Images</h1>
<p>Inline <img src="../media/inline.png" alt="inline alt" /> image.</p>
<figure>
<img src="../media/file0.png" alt="A cap" />
<figcaption>A cap</figcaption>
</figure>
<img src="../media/bare.png" alt="bare alt" />
<blockquote><img src="../media/in-quote.png" alt="quote alt" /></blockquote>
<figure>
<img src="../media/one.png" alt="one" />
<img src="../media/two.png" alt="two" />
<figcaption>Two images</figcaption>
</figure>
<figure><img src="../media/noalt.png" /></figure>
<svg xmlns="http://www.w3.org/2000/svg" width="10" height="10"><image href="../media/vector.png" /></svg>
<p>After the images.</p>
</body>
</html>
"""


def main():
    with zipfile.ZipFile(OUT, "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr(zipfile.ZipInfo("mimetype"), "application/epub+zip", zipfile.ZIP_STORED)
        z.writestr("META-INF/container.xml", CONTAINER)
        z.writestr("OEBPS/book.opf", OPF)
        z.writestr("OEBPS/text/ch1.xhtml", CH1)
        z.writestr("OEBPS/text/ch2.xhtml", CH2)
    print(f"wrote {OUT.name}")


if __name__ == "__main__":
    main()
