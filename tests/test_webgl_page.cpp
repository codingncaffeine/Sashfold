#include "JsTest.h"

#include "bindings/Realm.h"
#include "core/Base64.h"
#include "core/Bitmap.h"
#include "core/Png.h"
#include "dom/Dom.h"
#include "gpu/gl/Gpu.h"
#include "html/TreeBuilder.h"

#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

// WebGL as a page's script has it: the contexts a canvas hands out, the
// interfaces and their constants, drawing read back with readPixels, the
// canvas's picture as toDataURL, a 2D context and the host see it, textures
// made of the page's own pictures, the extensions, and a context lost and
// restored.
//
// It needs a Vulkan device, as test_webgl does: with none it says so and is
// not run, unless SASHFOLD_REQUIRE_GPU=1 makes that a failure.

using namespace sashfold;

namespace {

struct Page {
    std::unique_ptr<dom::Document> document = std::make_unique<dom::Document>();
    std::unique_ptr<bindings::Realm> realm;
    std::string console;
    std::map<std::string, net::FetchResponse> responses;

    explicit Page(std::string_view html)
    {
        bindings::HostHooks hooks;
        hooks.console = [this](std::string_view level, std::string_view message) {
            console += std::string(level) + ":" + std::string(message) + "|";
        };
        hooks.now = [] { return 1000.0; };
        hooks.fetch_resource = [this](net::Url const& target, net::ResourceRequest const&, net::RequestGuard const&) -> net::FetchResult {
            auto const it = responses.find(target.serialize());
            if (it == responses.end())
                return { std::nullopt, "no such resource" };
            net::FetchResponse response = it->second;
            response.final_url = target;
            return { std::move(response), "" };
        };
        realm = std::make_unique<bindings::Realm>(*document, *net::parse_url("https://example.test/page.html"), std::move(hooks));
        m_html = std::string(html);
    }
    void load()
    {
        html::parse_document_bytes_into(*document, m_html, realm.get());
        realm->document_parsed();
    }
    test::JsRun eval(std::string_view source)
    {
        js::Outcome const outcome = realm->run(source, "<test>");
        test::JsRun run;
        run.ok = outcome.ok;
        run.value = outcome.value;
        if (!outcome.ok) {
            run.thrown = realm->interpreter().describe(outcome.value);
            test::fail("threw " + run.thrown + " evaluating: " + std::string(source), __FILE__, __LINE__);
        }
        return run;
    }
    double number(std::string_view source)
    {
        test::JsRun const run = eval(source);
        if (run.ok && !run.value.is_number())
            test::fail("not a number: " + std::string(source), __FILE__, __LINE__);
        return run.ok && run.value.is_number() ? run.value.as_number() : -12345;
    }
    std::string string(std::string_view source)
    {
        test::JsRun const run = eval(source);
        if (run.ok && !run.value.is_string())
            test::fail("not a string: " + std::string(source), __FILE__, __LINE__);
        return run.ok && run.value.is_string() ? run.value.as_string()->to_utf8() : "";
    }
    bool boolean(std::string_view source)
    {
        test::JsRun const run = eval(source);
        if (run.ok && !run.value.is_boolean())
            test::fail("not a boolean: " + std::string(source), __FILE__, __LINE__);
        return run.ok && run.value.is_boolean() && run.value.as_boolean();
    }
    std::string throws(std::string_view source) { return test::eval_throws(realm->interpreter(), source); }
    // The loop's turn: queued tasks, then timers.
    void turn() { realm->run_pending(); }

private:
    std::string m_html;
};

char const* const helpers = R"js(
function px(gl, x, y) {
    var out = new Uint8Array(4);
    gl.readPixels(x, y, 1, 1, gl.RGBA, gl.UNSIGNED_BYTE, out);
    return Array.from(out).join(',');
}
function program(gl, vs, fs) {
    function shader(type, source) {
        var s = gl.createShader(type);
        gl.shaderSource(s, source);
        gl.compileShader(s);
        if (!gl.getShaderParameter(s, gl.COMPILE_STATUS))
            throw new Error(gl.getShaderInfoLog(s));
        return s;
    }
    var p = gl.createProgram();
    gl.attachShader(p, shader(gl.VERTEX_SHADER, vs));
    gl.attachShader(p, shader(gl.FRAGMENT_SHADER, fs));
    gl.bindAttribLocation(p, 0, 'position');
    gl.linkProgram(p);
    if (!gl.getProgramParameter(p, gl.LINK_STATUS))
        throw new Error(gl.getProgramInfoLog(p));
    return p;
}
function quad(gl) {
    var b = gl.createBuffer();
    gl.bindBuffer(gl.ARRAY_BUFFER, b);
    gl.bufferData(gl.ARRAY_BUFFER, new Float32Array([-1, -1, 1, -1, -1, 1, -1, 1, 1, -1, 1, 1]), gl.STATIC_DRAW);
    gl.enableVertexAttribArray(0);
    gl.vertexAttribPointer(0, 2, gl.FLOAT, false, 0, 0);
    return b;
}
var flatVS = 'attribute vec2 position; void main() { gl_Position = vec4(position, 0.0, 1.0); }';
var flatFS = 'precision mediump float; uniform vec4 color; void main() { gl_FragColor = color; }';
var texVS = 'attribute vec2 position; varying vec2 at; void main() { at = position * 0.5 + 0.5; gl_Position = vec4(position, 0.0, 1.0); }';
var texFS = 'precision mediump float; varying vec2 at; uniform sampler2D picture; void main() { gl_FragColor = texture2D(picture, at); }';
)js";

std::unique_ptr<Page> page_with(std::string_view body = "<canvas id=c width=16 height=16></canvas>")
{
    auto page = std::make_unique<Page>("<!DOCTYPE html>" + std::string(body));
    page->load();
    page->eval(helpers);
    page->eval("var c = document.getElementById('c');");
    return page;
}

void test_contexts()
{
    auto page = page_with("<canvas id=c width=16 height=16></canvas><canvas id=d></canvas><canvas id=e></canvas>");
    page->eval("var gl = c.getContext('webgl', { antialias: false });");
    CHECK(page->boolean("gl instanceof WebGLRenderingContext"));
    CHECK(page->boolean("c.getContext('webgl') === gl"));
    CHECK(page->boolean("c.getContext('experimental-webgl') === gl"));
    CHECK(page->boolean("c.getContext('2d') === null"));
    CHECK(page->boolean("c.getContext('webgl2') === null"));
    CHECK(page->boolean("gl.canvas === c"));
    CHECK_EQ(page->number("gl.drawingBufferWidth"), 16.0);
    CHECK_EQ(page->number("gl.drawingBufferHeight"), 16.0);
    CHECK(page->boolean("gl.isContextLost() === false"));
    CHECK(page->boolean("gl.getContextAttributes().antialias === false && gl.getContextAttributes().alpha === true"));
    // A canvas drawn on in 2D has no WebGL, and the default size is 300 by 150.
    page->eval("var d = document.getElementById('d'); d.getContext('2d');");
    CHECK(page->boolean("d.getContext('webgl') === null"));
    page->eval("var e = document.getElementById('e'); var gl2 = e.getContext('webgl2');");
    CHECK(page->boolean("gl2 instanceof WebGL2RenderingContext && !(gl2 instanceof WebGLRenderingContext)"));
    CHECK_EQ(page->number("gl2.drawingBufferWidth"), 300.0);
    CHECK(page->boolean("e.getContext('webgl') === null"));
    // The constants are on the interface and on every context.
    CHECK_EQ(page->number("WebGLRenderingContext.TRIANGLES"), 4.0);
    CHECK_EQ(page->number("gl.DEPTH_BUFFER_BIT"), 256.0);
    CHECK_EQ(page->number("gl.UNPACK_COLORSPACE_CONVERSION_WEBGL"), 37443.0);
    CHECK_EQ(page->number("WebGL2RenderingContext.TEXTURE_3D"), 32879.0);
    CHECK_EQ(page->number("gl2.INVALID_INDEX"), 4294967295.0);
    CHECK(page->boolean("gl.TEXTURE_3D === undefined && gl.texImage3D === undefined && typeof gl2.texImage3D === 'function'"));
    CHECK(page->boolean("(function () { 'use strict'; try { gl.TRIANGLES = 1; return false; } catch (e) { return e instanceof TypeError; } })()"));
    CHECK_EQ(page->string("gl.getParameter(gl.VERSION).slice(0, 9)"), "WebGL 1.0");
    CHECK_EQ(page->string("gl2.getParameter(gl2.VERSION).slice(0, 9)"), "WebGL 2.0");
    CHECK(page->boolean("gl.getParameter(gl.VIEWPORT) instanceof Int32Array && gl.getParameter(gl.VIEWPORT).join() === '0,0,16,16'"));
    CHECK(page->boolean("gl.getParameter(gl.COLOR_CLEAR_VALUE) instanceof Float32Array"));
    CHECK(page->boolean("gl.getParameter(gl.COLOR_WRITEMASK).join() === 'true,true,true,true'"));
    CHECK_EQ(page->number("gl.getError()"), 0.0);
    // Wrong kinds of object are a TypeError; null is fine where it means "none".
    CHECK_EQ(page->throws("gl.bindBuffer(gl.ARRAY_BUFFER, gl.createTexture())").substr(0, 9), "TypeError");
    CHECK_EQ(page->throws("gl.attachShader(null, null)").substr(0, 9), "TypeError");
    CHECK_EQ(page->throws("gl.clear()").substr(0, 9), "TypeError");
    page->eval("gl.bindBuffer(gl.ARRAY_BUFFER, null); gl.deleteBuffer(null); gl.useProgram(null);");
    CHECK_EQ(page->number("gl.getError()"), 0.0);
    // An object of another context is an error, not an exception.
    page->eval("gl.bindBuffer(gl.ARRAY_BUFFER, gl2.createBuffer());");
    CHECK_EQ(page->number("gl.getError()"), 1282.0);
    // What is bound keeps its wrapper, and whatever the page hung on it.
    page->eval("(function () { var b = gl.createBuffer(); b.mark = 'kept'; gl.bindBuffer(gl.ARRAY_BUFFER, b); })();");
    page->realm->interpreter().heap().collect();
    CHECK_EQ(page->string("gl.getParameter(gl.ARRAY_BUFFER_BINDING).mark"), "kept");
    CHECK(page->boolean("gl.isBuffer(gl.getParameter(gl.ARRAY_BUFFER_BINDING))"));
    CHECK(page->boolean("gl.isBuffer(gl.createBuffer()) === false"));
}

void test_drawing_and_reading()
{
    auto page = page_with();
    page->eval("var gl = c.getContext('webgl', { antialias: false });");
    CHECK_EQ(page->string("px(gl, 0, 0)"), "0,0,0,0");
    page->eval("gl.clearColor(1, 0, 0, 1); gl.clear(gl.COLOR_BUFFER_BIT);");
    CHECK_EQ(page->string("px(gl, 5, 5)"), "255,0,0,255");
    // The lower left triangle in green: the bottom row is readPixels' first.
    page->eval("var p = program(gl, flatVS, flatFS); gl.useProgram(p); quad(gl);"
               "gl.uniform4f(gl.getUniformLocation(p, 'color'), 0, 1, 0, 1); gl.drawArrays(gl.TRIANGLES, 0, 3);");
    CHECK_EQ(page->number("gl.getError()"), 0.0);
    CHECK_EQ(page->string("px(gl, 2, 2)"), "0,255,0,255");
    CHECK_EQ(page->string("px(gl, 13, 13)"), "255,0,0,255");
    CHECK(page->boolean("gl.getUniform(p, gl.getUniformLocation(p, 'color')) instanceof Float32Array"));
    CHECK_EQ(page->string("gl.getActiveUniform(p, 0).name"), "color");
    CHECK_EQ(page->number("gl.getActiveUniform(p, 0).type"), 35666.0);
    CHECK_EQ(page->string("gl.getActiveAttrib(p, 0).name"), "position");
    CHECK(page->boolean("gl.getAttachedShaders(p).length === 2 && gl.getAttachedShaders(p)[0] instanceof WebGLShader"));
    CHECK(page->boolean("gl.getUniformLocation(p, 'nothing') === null"));
    page->eval("gl.uniform1f(null, 1);");
    CHECK_EQ(page->number("gl.getError()"), 0.0);
    CHECK(page->boolean("gl.getShaderPrecisionFormat(gl.FRAGMENT_SHADER, gl.HIGH_FLOAT).precision === 23"));
    // A shader that does not compile says why.
    page->eval("var bad = gl.createShader(gl.FRAGMENT_SHADER); gl.shaderSource(bad, 'void main() { gl_FragColor = 1; }'); gl.compileShader(bad);");
    CHECK(page->boolean("gl.getShaderParameter(bad, gl.COMPILE_STATUS) === false && gl.getShaderInfoLog(bad).length > 0"));
    // As a picture the canvas is the right way up: the green triangle is at
    // the bottom left, so the top left pixel is red and the bottom left green.
    std::string const url = page->string("c.toDataURL()");
    std::string const prefix = "data:image/png;base64,";
    CHECK(url.starts_with(prefix));
    if (url.starts_with(prefix)) {
        std::optional<std::vector<std::uint8_t>> const bytes = base64_decode(url.substr(prefix.size()));
        std::optional<Bitmap> const picture = bytes ? decode_png(*bytes) : std::nullopt;
        CHECK(picture.has_value());
        if (picture) {
            CHECK_EQ(picture->width(), 16);
            CHECK(picture->pixel(0, 0) == Color::rgb(255, 0, 0));
            CHECK(picture->pixel(0, 15) == Color::rgb(0, 255, 0));
        }
    }
    // A 2D canvas draws it the same way up.
    page->eval("var two = document.createElement('canvas'); two.width = 16; two.height = 16; var x = two.getContext('2d'); x.drawImage(c, 0, 0);");
    CHECK_EQ(page->string("Array.from(x.getImageData(0, 0, 1, 1).data).join(',')"), "255,0,0,255");
    CHECK_EQ(page->string("Array.from(x.getImageData(0, 15, 1, 1).data).join(',')"), "0,255,0,255");
    // The host is shown the canvas, and then the drawing buffer is cleared.
    std::vector<bindings::VideoFrame> const frames = page->realm->video_frames();
    CHECK_EQ(frames.size(), std::size_t { 1 });
    if (!frames.empty() && frames[0].bitmap) {
        CHECK(frames[0].bitmap->pixel(0, 0) == Color::rgb(255, 0, 0));
        CHECK(frames[0].bitmap->pixel(0, 15) == Color::rgb(0, 255, 0));
    }
    CHECK_EQ(page->string("px(gl, 2, 2)"), "0,0,0,0");
    std::uint64_t const shown = frames.empty() ? 0 : frames[0].frames;
    // Nothing drawn since: the host has nothing new to paint.
    std::vector<bindings::VideoFrame> const again = page->realm->video_frames();
    CHECK(!again.empty() && again[0].frames == shown);
    page->eval("gl.clearColor(0, 0, 1, 1); gl.clear(gl.COLOR_BUFFER_BIT);");
    std::vector<bindings::VideoFrame> const after = page->realm->video_frames();
    CHECK(!after.empty() && after[0].frames != shown);
    if (!after.empty() && after[0].bitmap)
        CHECK(after[0].bitmap->pixel(3, 3) == Color::rgb(0, 0, 255));
    // A canvas made another size has a new buffer.
    page->eval("c.width = 8;");
    CHECK_EQ(page->number("gl.drawingBufferWidth"), 8.0);
    CHECK_EQ(page->string("px(gl, 2, 2)"), "0,0,0,0");
    CHECK_EQ(page->number("gl.getError()"), 0.0);
    // Reading into the wrong kind of array is an error; into none, too.
    page->eval("gl.readPixels(0, 0, 1, 1, gl.RGBA, gl.UNSIGNED_BYTE, new Float32Array(4));");
    CHECK_EQ(page->number("gl.getError()"), 1282.0);
    page->eval("gl.readPixels(0, 0, 1, 1, gl.RGBA, gl.UNSIGNED_BYTE, null);");
    CHECK_EQ(page->number("gl.getError()"), 1281.0);
}

void test_textures_from_the_page()
{
    auto page = page_with();
    page->eval("var gl = c.getContext('webgl', { antialias: false });"
               "var p = program(gl, texVS, texFS); gl.useProgram(p); quad(gl);"
               "var t = gl.createTexture(); gl.bindTexture(gl.TEXTURE_2D, t);"
               "gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.NEAREST); gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.NEAREST);"
               "gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE); gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);");
    // A 2D canvas, red on top and blue below: its top row is the texture's
    // first row, which is drawn at the bottom unless it is flipped.
    page->eval("var two = document.createElement('canvas'); two.width = 2; two.height = 2; var x = two.getContext('2d');"
               "x.fillStyle = '#f00'; x.fillRect(0, 0, 2, 1); x.fillStyle = '#00f'; x.fillRect(0, 1, 2, 1);"
               "gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE, two); gl.drawArrays(gl.TRIANGLES, 0, 6);");
    CHECK_EQ(page->number("gl.getError()"), 0.0);
    CHECK_EQ(page->string("px(gl, 4, 4)"), "255,0,0,255");
    CHECK_EQ(page->string("px(gl, 4, 12)"), "0,0,255,255");
    page->eval("gl.pixelStorei(gl.UNPACK_FLIP_Y_WEBGL, true);"
               "gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE, two); gl.drawArrays(gl.TRIANGLES, 0, 6);");
    CHECK_EQ(page->string("px(gl, 4, 4)"), "0,0,255,255");
    CHECK_EQ(page->string("px(gl, 4, 12)"), "255,0,0,255");
    page->eval("gl.pixelStorei(gl.UNPACK_FLIP_Y_WEBGL, false);");
    // An ImageData's colors are not multiplied by alpha unless asked:
    // (200, 100, 50) at an alpha of 51 becomes (40, 20, 10).
    page->eval("var data = new ImageData(new Uint8ClampedArray([200, 100, 50, 51]), 1, 1);"
               "gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE, data); gl.drawArrays(gl.TRIANGLES, 0, 6);");
    CHECK_EQ(page->string("px(gl, 4, 4)"), "200,100,50,51");
    page->eval("gl.pixelStorei(gl.UNPACK_PREMULTIPLY_ALPHA_WEBGL, true);"
               "gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE, data); gl.drawArrays(gl.TRIANGLES, 0, 6);");
    CHECK_EQ(page->string("px(gl, 4, 4)"), "40,20,10,51");
    page->eval("gl.pixelStorei(gl.UNPACK_PREMULTIPLY_ALPHA_WEBGL, false);");
    // In Display P3 when the page asks for it, and no longer when it does
    // not; a space there is none of changes nothing. sRGB's red is
    // (234, 51, 35) there and its green (117, 251, 76).
    page->eval("var show = function (space, bytes) { gl.unpackColorSpace = space;"
               " gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE, new ImageData(new Uint8ClampedArray(bytes), 1, 1));"
               " gl.drawArrays(gl.TRIANGLES, 0, 6); return gl.unpackColorSpace + ' ' + px(gl, 4, 4); };");
    CHECK_EQ(page->string("show('display-p3', [255, 0, 0, 255])"), "display-p3 234,51,35,255");
    CHECK_EQ(page->string("show('nothing', [0, 255, 0, 255])"), "display-p3 117,251,76,255");
    CHECK_EQ(page->string("show('srgb', [0, 255, 0, 255])"), "srgb 0,255,0,255");
    // A typed array, and a part of the level written over.
    page->eval("gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, 2, 1, 0, gl.RGBA, gl.UNSIGNED_BYTE, new Uint8Array([9, 8, 7, 255, 1, 2, 3, 255]));"
               "gl.texSubImage2D(gl.TEXTURE_2D, 0, 1, 0, 1, 1, gl.RGBA, gl.UNSIGNED_BYTE, new Uint8Array([4, 5, 6, 255])); gl.drawArrays(gl.TRIANGLES, 0, 6);");
    CHECK_EQ(page->string("px(gl, 4, 4)"), "9,8,7,255");
    CHECK_EQ(page->string("px(gl, 12, 4)"), "4,5,6,255");
    CHECK_EQ(page->number("gl.getError()"), 0.0);
    page->eval("gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, 1, 1, 0, gl.RGBA, gl.UNSIGNED_BYTE, new Uint16Array(4));");
    CHECK_EQ(page->number("gl.getError()"), 1282.0);
    page->eval("gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, 2, 2, 0, gl.RGBA, gl.UNSIGNED_BYTE, new Uint8Array(15));");
    CHECK_EQ(page->number("gl.getError()"), 1282.0);
    CHECK_EQ(page->throws("gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE, {})").substr(0, 9), "TypeError");
    CHECK_EQ(page->throws("gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE)").substr(0, 9), "TypeError");
    // A picture of another origin taints: a texture is not made of it.
    Bitmap one(1, 1, Color::rgb(10, 20, 30));
    net::FetchResponse response;
    response.status = 200;
    response.body = encode_png(one);
    response.headers.push_back({ "content-type", "image/png" });
    page->responses["https://other.test/one.png"] = response;
    page->responses["https://example.test/one.png"] = response;
    page->eval("var theirs = new Image(); theirs.src = 'https://other.test/one.png'; var ours = new Image(); ours.src = 'https://example.test/one.png';");
    page->turn();
    CHECK_EQ(page->throws("gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE, theirs)").substr(0, 13), "SecurityError");
    page->eval("gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE, ours); gl.drawArrays(gl.TRIANGLES, 0, 6);");
    CHECK_EQ(page->number("gl.getError()"), 0.0);
    CHECK_EQ(page->string("px(gl, 4, 4)"), "10,20,30,255");
}

void test_extensions_and_loss()
{
    auto page = page_with();
    page->eval("var gl = c.getContext('webgl', { antialias: false });");
    CHECK(page->boolean("gl.getSupportedExtensions().indexOf('OES_vertex_array_object') >= 0"));
    CHECK(page->boolean("gl.getSupportedExtensions().indexOf('EXT_disjoint_timer_query') < 0"));
    CHECK(page->boolean("gl.getExtension('no_such_extension') === null"));
    page->eval("var vao = gl.getExtension('OES_vertex_array_object');");
    CHECK(page->boolean("vao === gl.getExtension('oes_vertex_array_object')"));
    CHECK_EQ(page->number("vao.VERTEX_ARRAY_BINDING_OES"), 34229.0);
    page->eval("var a = vao.createVertexArrayOES(); vao.bindVertexArrayOES(a);");
    CHECK(page->boolean("gl.getParameter(vao.VERTEX_ARRAY_BINDING_OES) === a && vao.isVertexArrayOES(a)"));
    page->eval("vao.bindVertexArrayOES(null);");
    // An index of four bytes is an error until its extension is asked for.
    page->eval("var p = program(gl, flatVS, flatFS); gl.useProgram(p); quad(gl);"
               "var i = gl.createBuffer(); gl.bindBuffer(gl.ELEMENT_ARRAY_BUFFER, i);"
               "gl.bufferData(gl.ELEMENT_ARRAY_BUFFER, new Uint32Array([0, 1, 2]), gl.STATIC_DRAW); gl.drawElements(gl.TRIANGLES, 3, gl.UNSIGNED_INT, 0);");
    CHECK_EQ(page->number("gl.getError()"), 1280.0);
    page->eval("gl.getExtension('OES_element_index_uint'); gl.drawElements(gl.TRIANGLES, 3, gl.UNSIGNED_INT, 0);");
    CHECK_EQ(page->number("gl.getError()"), 0.0);
    CHECK_EQ(page->string("gl.getExtension('WEBGL_debug_renderer_info') && gl.getParameter(37446)"), "Sashfold WebGL");
    // Lost by the extension: the event comes in a task, calls answer
    // nothing, and the error is said once.
    page->eval("var lose = gl.getExtension('WEBGL_lose_context'); var events = [];"
               "c.addEventListener('webglcontextlost', function (e) { events.push('lost:' + (e instanceof WebGLContextEvent)); e.preventDefault(); });"
               "c.addEventListener('webglcontextrestored', function (e) { events.push('restored'); });"
               "var before = gl.createBuffer(); lose.loseContext();");
    CHECK(page->boolean("gl.isContextLost()"));
    CHECK_EQ(page->string("events.join()"), "");
    CHECK_EQ(page->number("gl.getError()"), 37442.0);
    CHECK_EQ(page->number("gl.getError()"), 0.0);
    // A lost context still hands out objects; they are no context's.
    CHECK(page->boolean("gl.createBuffer() instanceof WebGLBuffer && gl.getParameter(gl.VERSION) === null && gl.isBuffer(before) === false"));
    CHECK_EQ(page->number("gl.checkFramebufferStatus(gl.FRAMEBUFFER)"), 36061.0);
    page->turn();
    CHECK_EQ(page->string("events.join()"), "lost:true");
    page->eval("lose.restoreContext();");
    CHECK(page->boolean("gl.isContextLost()"));
    page->turn();
    CHECK_EQ(page->string("events.join()"), "lost:true,restored");
    CHECK(page->boolean("gl.isContextLost() === false"));
    // What was made before the loss belongs to no context now.
    page->eval("gl.bindBuffer(gl.ARRAY_BUFFER, before);");
    CHECK_EQ(page->number("gl.getError()"), 1282.0);
    page->eval("gl.clearColor(0, 1, 0, 1); gl.clear(gl.COLOR_BUFFER_BIT);");
    CHECK_EQ(page->string("px(gl, 1, 1)"), "0,255,0,255");
    page->eval("lose.restoreContext();");
    CHECK_EQ(page->number("gl.getError()"), 1282.0);
}

void test_too_many_contexts()
{
    auto page = page_with();
    page->eval("var all = []; var lost = 0;"
               "for (var i = 0; i < 17; ++i) { var k = document.createElement('canvas'); k.width = k.height = 2;"
               "  k.addEventListener('webglcontextlost', function () { ++lost; }); all.push(k.getContext('webgl')); }");
    CHECK(page->boolean("all[0].isContextLost() && !all[1].isContextLost() && !all[16].isContextLost()"));
    page->turn();
    CHECK_EQ(page->number("lost"), 1.0);
    CHECK(page->console.find("too many contexts") != std::string::npos);
}

void test_webgl2()
{
    auto page = page_with();
    page->eval("var gl = c.getContext('webgl2', { antialias: false });");
    CHECK(page->boolean("gl !== null"));
    page->eval("var vs = '#version 300 es\\nin vec2 position; void main() { gl_Position = vec4(position, 0.0, 1.0); }';"
               "var fs = '#version 300 es\\nprecision mediump float; uniform vec4 color; out vec4 result; void main() { result = color; }';"
               "var p = program(gl, vs, fs); gl.useProgram(p); var a = gl.createVertexArray(); gl.bindVertexArray(a); quad(gl);"
               "gl.uniform4fv(gl.getUniformLocation(p, 'color'), [9, 9, 0.2, 0.4, 0.6, 1.0, 9], 2, 4); gl.drawArrays(gl.TRIANGLES, 0, 6);");
    CHECK_EQ(page->number("gl.getError()"), 0.0);
    CHECK_EQ(page->string("px(gl, 3, 3)"), "51,102,153,255");
    CHECK(page->boolean("gl.getParameter(gl.VERTEX_ARRAY_BINDING) === a && gl.isVertexArray(a)"));
    // A buffer read back, and a texture with storage that is zeros.
    page->eval("var b = gl.createBuffer(); gl.bindBuffer(gl.COPY_READ_BUFFER, b); gl.bufferData(gl.COPY_READ_BUFFER, new Uint8Array([1, 2, 3, 4]), gl.STATIC_READ);"
               "var out = new Uint8Array(3); gl.getBufferSubData(gl.COPY_READ_BUFFER, 1, out);");
    CHECK_EQ(page->string("out.join()"), "2,3,4");
    page->eval("var t = gl.createTexture(); gl.bindTexture(gl.TEXTURE_2D, t); gl.texStorage2D(gl.TEXTURE_2D, 1, gl.RGBA8, 4, 4);"
               "var f = gl.createFramebuffer(); gl.bindFramebuffer(gl.FRAMEBUFFER, f);"
               "gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, t, 0);");
    CHECK_EQ(page->number("gl.checkFramebufferStatus(gl.FRAMEBUFFER)"), 36053.0);
    CHECK_EQ(page->string("px(gl, 1, 1)"), "0,0,0,0");
    CHECK(page->boolean("gl.getTexParameter(gl.TEXTURE_2D, gl.TEXTURE_IMMUTABLE_FORMAT) === true"));
    page->eval("gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA8, 4, 4, 0, gl.RGBA, gl.UNSIGNED_BYTE, null);");
    CHECK_EQ(page->number("gl.getError()"), 1282.0);
    // A sync is not signaled in the turn it was made in.
    page->eval("var s = gl.fenceSync(gl.SYNC_GPU_COMMANDS_COMPLETE, 0);");
    CHECK_EQ(page->number("gl.getSyncParameter(s, gl.SYNC_STATUS)"), 37144.0);
    page->turn();
    CHECK_EQ(page->number("gl.getSyncParameter(s, gl.SYNC_STATUS)"), 37145.0);
    CHECK_EQ(page->number("gl.getError()"), 0.0);
}

}

int main()
{
    std::string error;
    if (!gpu::gl::Gpu::shared(error)) {
        char const* const required = std::getenv("SASHFOLD_REQUIRE_GPU");
        if (required && std::string(required) == "1") {
            std::cerr << "FAILED webgl_page: no Vulkan device (" << error << ")\n";
            return 1;
        }
        std::cout << "SKIP webgl_page: no Vulkan device (" << error << ")\n";
        return 0;
    }
    test_contexts();
    test_drawing_and_reading();
    test_textures_from_the_page();
    test_extensions_and_loss();
    test_too_many_contexts();
    test_webgl2();
    return test::report("webgl_page");
}
