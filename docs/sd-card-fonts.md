# SD Card Fonts

CrossPoint loads additional reading fonts from the SD card, including fonts
with extended Unicode coverage (CJK, Cyrillic, Greek, etc.).

SD fonts are TrueType/OpenType files: `.ttf`, `.otf` and `.ttc`. The reader
draws them directly at any size, so there is nothing to convert. Loading them
needs external RAM; devices without it use the built-in reading fonts only.

If you distribute font copies, keep the applicable notices with those copies.
The notices for the built-in fonts are in [licenses/fonts.txt](../licenses/fonts.txt).

## BOOX Picco

On BOOX Picco, put reading fonts in `/fonts` on the SD card. Copy a single
`.ttf` there for a standalone family. To use matching regular, bold, italic
and bold italic files, put them together in `/fonts/Family Name/`. Picco
streams the selected family from the card. Choose it in **Settings → Reader**,
or in **Text** from the EPUB toolbar. When no saved family is available, Picco
selects a family named `Bookerly` if there is one, otherwise the first usable family.

Picco uses an SD font for book text. The interface keeps its own fonts so you
can use Settings and USB Drive before installing a book font. Drop caps use
the same engine and the same `/fonts` list. **Default** uses the reading family.
The drop-cap rows live in **Settings → Reader → Text Settings**, under **Chapter Openings**. **Drop Cap Height**
chooses two, three, or four lines for the initial that the reader creates at the start of an
EPUB chapter (three by default), and **Drop Cap Font Size** scales the letter itself from 50%
to 200% of the size that fills those lines, for faces that sit small or large in their box.
An opening quote or bracket that the drop-cap font has no glyph for is left out.

## Installing Fonts on Other Devices

### Option 1: Copy to the SD card

Copy a `.ttf`, `.otf`, or `.ttc` file into one of two locations on the SD card:

- `/.fonts/` — hidden directory (keeps the SD root tidy when mounted on a
  desktop)
- `/fonts/` — visible directory (use this if your OS hides dot-files and you'd
  rather see the folder in your file manager)

The filename without its extension becomes the family name. For example,
`/fonts/Bookerly.ttf` appears as `Bookerly` in **Settings > Reader > Font Family**.

For a family with separate styles, put its files in one subfolder. The folder
name becomes the family name. For example:

    /fonts/Bookerly/Bookerly-Regular.ttf
    /fonts/Bookerly/Bookerly-Bold.ttf
    /fonts/Bookerly/Bookerly-Italic.ttf
    /fonts/Bookerly/Bookerly-BoldItalic.ttf

The reader selects regular, bold, italic, and bold italic faces from the font
files, using each file's own weight and italic information. One regular file is
enough; the reader derives missing styles.

Both roots are scanned at boot and the results are merged. If both contain the
same family name, the copy in `/.fonts/` takes priority.

To remove a loose font file, delete that file from the SD card.

### Option 2: Upload via web browser

1. Start **File Transfer** and connect through **Join Network** or **Create Hotspot**
2. Open the web interface URL shown on the reader
3. Navigate to the **Fonts** tab
4. Upload `.ttf` or `.otf` files using the upload form

The Fonts page can also delete families stored in subfolders. To remove a loose
font file, delete that file from the SD card.

## Sizes

SD fonts are scalable across whole point sizes from 8 to 22 pt. Choose the size
in **Settings > Reader > Font Size**.

## Non-Latin Scripts Fallback in the User Interface

The built-in UI fonts are Latin-only, so by default the interface (book titles
in the library, file names in the browser, list rows, headers) shows
replacement boxes for non-Latin text — CJK, Greek, Cyrillic, Armenian, and any
other script outside the built-in fonts — even when book *content* renders
correctly with a selected SD-card font.

To avoid shipping every script's glyph set in flash, CrossPoint instead reuses
the SD-card font you already selected: when a UI string contains a character
the built-in font cannot draw, that whole string is rendered with your selected
SD-card font instead.

The fallback is **size-matched**. The built-in UI fonts render at 8 pt
(small/author lines), 10 pt (list rows) and 12 pt (book-cover titles, headers),
and the reader draws your SD family at those same sizes. Non-Latin book names
therefore appear at the same size as the Latin text around them.

What this means in practice:

- Select a non-Latin-capable SD font under **Settings > Reader > Font Family**.
  That single selection drives both book content *and* size-matched fallback in
  the UI.
- Pure-Latin UI strings keep the crisp built-in font; only strings that
  actually contain a character the built-in font lacks are routed to the SD
  font.
- The fallback is per *string*, not per glyph: a mixed title such as
  `三体 Vol.1` renders entirely in the SD font (including the Latin part). If
  that SD font is a `Mono` family, the Latin portion will appear half/full
  width.
- If no SD font is selected (a built-in reading font is active), there is no
  fallback and the UI again shows boxes for non-Latin text — pick an SD font
  covering that script to restore it.

## Indic scripts

Indic scripts need shaping: vowel signs move around their consonants and
consonant clusters join into conjuncts. CrossPoint shapes Devanagari, Bengali,
Gurmukhi, Gujarati, Odia, Tamil, Telugu, Kannada, Malayalam, and Sinhala with
its own OpenType shaper (`lib/OtShaper`), straight from the TTF or OTF file on
the SD card. Text is shaped in the book's language (its `dc:language`), so
Marathi and Nepali use their own Devanagari letterforms where the font has them.
