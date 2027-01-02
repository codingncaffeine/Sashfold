# Fuzzing

House rule: **every parser lands with its libFuzzer harness the same week it
is born**, with its corpus committed beside it. A fuzzer crash is a
stop-the-line P0.

Build with `-DSASHFOLD_FUZZ=ON` on a clang toolchain, then e.g.:

    ./build/fuzz_html_tokenizer -timeout=5 fuzz/corpus/html_tokenizer

That build is instrumented end to end — the coverage hooks, AddressSanitizer
and UndefinedBehaviorSanitizer on every object, not only the harness — so a
harness sees and checks the code it drives. A run's `cov:` count is the
proof: a harness over a real decoder reports hundreds of edges, and one
reporting a dozen is looking at its own file. Undefined behaviour is fatal
in this build, so a signed overflow is a crash with an artifact, not a line
in the log.

`Options.cpp`, linked into every harness, turns off one AddressSanitizer
check, the allocator/deallocator match: libFuzzer's runtime on some
toolchains brings its own operator new and delete into the link, which
reach malloc and free directly and make a nothrow allocation freed through
them read as a mismatch in correct code. The sanitizer lane, with no
libFuzzer in the link, keeps that check.

Harnesses:

- `html_tokenizer.cpp` — the HTML tokenizer (seed corpus in
  `corpus/html_tokenizer/`); a short smoke run also executes in CI.
- `html_tree.cpp` — tree construction, fed the same corpus.
- `css_tokenizer.cpp`, `css_parser.cpp` — the CSS front end.
- `url.cpp` — the URL parser.
- `inflate.cpp` — zlib, gzip and raw deflate streams.
- `http_response.cpp` — HTTP/1.1 response heads and bodies.
- `x509.cpp` — DER, X.509 certificates and CRLs (seed corpus: the test
  PKI of `tests/fixtures/x509/`, as DER).
- `truetype.cpp` — the TrueType reader: table directory, cmap, glyf,
  composites (seed: a small Sashfold Mono from `gen_font --seed`); smoke run
  in CI.
- `otl.cpp` — the text shaper: a font from the input, its GDEF, GSUB,
  GPOS, kern and cmap tables applied by shaping fixed strings in eight
  scripts with and without features (seed: the fonts of
  `corpus/truetype/`, or any font file).
- `pdf.cpp` — the PDF reader's file layer: cross-reference tables and streams,
  the rebuild, object streams, the security handler, every filter, ICC
  profiles (seeds: a hand-written file and an AES-128 one from
  tools/pdf-make-encrypted.py, a page in an ICCBased space, and three
  synthetic profiles written by `test_icc --dump`).
- `png.cpp` — the PNG decoder: chunks, filters, interlace, palettes (seed: a
  small render by our own encoder); smoke run in CI.
- `gif.cpp` — the GIF decoder: blocks, color tables, LZW, interlace (seed:
  the 1x1 transparent pixel); smoke run in CI.
- `webp.cpp` — the WebP decoder: the container, lossy and lossless
  pictures, the alpha chunk, and an animation's frames found and decoded
  one by one (seeds: small still pictures of each kind and two animated
  ones from the tests' fixtures); smoke run in CI.
- `animated.cpp` — pictures that move: an animated GIF, PNG or WebP opened
  and played frame by frame, each frame composed onto the canvas as the
  file says (seeds: the tests' animated fixtures); smoke run in CI.
- `jpeg.cpp` — the JPEG decoder: markers, tables, the entropy decoder, the
  IDCT (seed: a tiny baseline file written by the test encoder); smoke run
  in CI.
- `bmp.cpp` — the BMP and ICO decoders: the DIB headers, palettes, masks,
  the run-length forms, the icon directory and its AND mask (seeds: a
  24-bit and an RLE8 bitmap, a 16-pixel icon); smoke run in CI.
- `webm.cpp` — the WebM stream parser: element headers and sizes, the
  initialization segment, Clusters with and without a size, block groups and
  every lacing, fed whole and then in pieces whose lengths the input chooses
  (seeds: a second of VP9 and a second of Opus from ffmpeg's test sources);
  smoke run in CI.
- `h264.cpp` — the H.264 software decoder end to end through the host's
  buffer bookkeeping: parameter sets, slice headers, CAVLC and CABAC slice
  data, prediction, reconstruction and the deblocking filter, fed as one
  Annex B stream and then in access units whose lengths the input chooses,
  pictures capped at 4096 macroblocks (seeds: four pictures each of ten
  `tools/h264-make-tests.sh` clips — CAVLC, CABAC, every partition, temporal
  direct, slices, a scaling matrix, intra only, weights, MBAFF frames with
  CABAC and with CAVLC — and of three more for the pictures that are not
  8 bits 4:2:0: 10 bits, 4:2:2 and 4:4:4); smoke run in CI.
- `http2.cpp` — what an HTTP/2 server sends: frames fed in pieces whose
  length the input chooses, each checked and read by its type, and the header
  blocks taken through one HPACK decoder; smoke run in CI.
- `websocket.cpp` — what a WebSocket server sends after the handshake: frames
  fed whole and in pieces, which must give the same messages; smoke run in CI.
- `tls.cpp` — what a TLS server sends, for TLS 1.3 and 1.2: records, handshake
  messages, and the data after them. It is linked with its own copy of the
  engine, in which nothing is encrypted and every signature is accepted, so
  that the input is read all the way in; smoke run in CI.
- `encodings.cpp` — the bytes of a page before they are text: the legacy
  encodings decoded whole and in two pieces, the encoding guessed, and the
  text written back; smoke run in CI.
- `page_drawn.cpp` — what a page says it shows: the message the window reads
  to draw it, and the pictures put together from it; smoke run in CI.
- `page_said.cpp` — what a page says of itself: its history, its title and
  what it asks of the window, read, written again and compared; smoke run
  in CI.
- `page_line.cpp` — the messages between a page's process and the window,
  each read, written again and compared; smoke run in CI.
- `wasm.cpp` — WebAssembly modules: decoded, validated, and every function
  body compiled for the interpreter; smoke run in CI.
- `script.cpp` — the JavaScript lexer and parser, with the input read as a
  script and as a module. Nothing is run; smoke run in CI.
- `regex.cpp` — regular expressions: the input gives the flags, the pattern
  and the text to match, under a small step budget; smoke run in CI.
- `extension.cpp` — what an extension's author writes: the package header, the
  manifest, match patterns, and request rules matched against a request;
  smoke run in CI.
- `headers.cpp` — content security policies, cookie dates, and the compressed
  bookmarks file imported from another browser; smoke run in CI.
- `dbus.cpp` — messages from the desktop's message bus (Linux): each one is
  decoded, encoded again, and checked to still mean what was allowed; smoke
  run in CI.
- `xkb.cpp` — the keyboard map a Wayland compositor sends (Linux): parsed, and
  a few keys looked up; smoke run in CI.
