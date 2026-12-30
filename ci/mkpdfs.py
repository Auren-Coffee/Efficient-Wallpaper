"""Seed PDFs that hit the reflow heuristics: headings, lists, code, tables, images, notes, columns."""
import io, sys
from reportlab.pdfgen import canvas
from reportlab.lib.pagesizes import letter
from reportlab.lib.utils import ImageReader
from PIL import Image

out = sys.argv[1]
LINE = "This is ordinary body text, long enough to set the column width of the page."

def pdf(name, draw, pages=1, **kw):
    c = canvas.Canvas(f"{out}/{name}.pdf", pagesize=letter, **kw)
    for i in range(pages):
        draw(c, i)
        c.showPage()
    c.save()

def text(c, x, y, s, font="Times-Roman", size=11):
    c.setFont(font, size)
    c.drawString(x, y, s)

def body(c, top=600, n=20, x=72):
    for k in range(n):
        text(c, x, top - 14 * k, LINE)

def inject(c, i):
    body(c)
    text(c, 72, 250, "<img src=x onerror=alert(1)>", "Courier")

def code(c, i):
    body(c)
    for k, s in enumerate(["def f(x):", "if x:", "return 1"]):
        text(c, 72, 270 - 13 * k, s, "Courier")

def short(c, i):
    body(c)
    for k, s in enumerate(["1", "i", "x", "(", "1.", "a)", "-"]):
        text(c, 72, 300 - 30 * k, s)

def book(c, i):
    text(c, 72, 760, "Running Header")
    text(c, 300, 30, str(i + 1))
    text(c, 72, 700, f"Chapter {i + 1}", "Times-Bold", 22)
    text(c, 72, 660, "1.2 Numbered Section", "Times-Bold", 13)
    body(c, 630, 12)
    for k in range(3):
        text(c, 90, 440 - 14 * k, f"{k + 1}. list item <&\"'>")
    text(c, 72, 390, "A hyphen-")
    text(c, 72, 376, "ated word and well-known compounds.")
    text(c, 72, 80, "1 A small footnote.", size=7)

def table(c, i):
    body(c, 700, 6)
    xs, ys = [72, 220, 370, 520], [500, 470, 440, 410]
    c.grid(xs, ys)
    for r in range(3):
        for k in range(3):
            text(c, xs[k] + 5, ys[r] - 20, f"cell {r}{k}")

def image(c, i):
    body(c, 700, 8)
    b = io.BytesIO()
    Image.new("RGB", (200, 150), (200, 60, 30)).save(b, "PNG")
    c.drawImage(ImageReader(b), 150, 300, 300, 220)

def columns(c, i):
    for k in range(30):
        text(c, 60, 700 - 14 * k, "left column words here")
        text(c, 330, 700 - 14 * k, "right column words here")

def huge(c, i):
    c.setPageSize((14400, 14400))
    text(c, 100, 100, "huge page")

def thin(c, i):
    c.setPageSize((3, 14400))

pdf("inject", inject); pdf("code", code); pdf("short", short); pdf("book", book, 30)
pdf("table", table); pdf("image", image, 3); pdf("columns", columns, 2)
pdf("huge", huge); pdf("thin", thin); pdf("empty", lambda c, i: None)
pdf("locked", book, encrypt="secret")
open(f"{out}/garbage.pdf", "wb").write(b"%PDF-1.7\nnot really a pdf")
open(f"{out}/zero.pdf", "wb").close()
