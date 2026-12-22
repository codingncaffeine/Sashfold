#include "Test.h"

#include "bindings/Driver.h"
#include "bindings/Realm.h"
#include "dom/Dom.h"
#include "html/Serializer.h"
#include "html/TreeBuilder.h"
#include "net/Url.h"

#include <memory>
#include <string>
#include <string_view>

// A reader's keys carried out by bindings::InputDriver on a page with no
// window: the events a key fires and what it then does — text typed into an
// editing host and into a field, a Backspace that joins two paragraphs and
// the range its beforeinput names for it, the change a field owes when it
// loses the focus, a number stepped by an arrow.

using namespace sashfold;

namespace {

struct Page {
    std::unique_ptr<dom::Document> document = std::make_unique<dom::Document>();
    std::unique_ptr<bindings::Realm> realm;
    std::unique_ptr<bindings::InputDriver> driver;
    std::string console;
    double clock = 1000;

    explicit Page(std::string_view html)
    {
        bindings::HostHooks hooks;
        hooks.console = [this](std::string_view, std::string_view message) { console += std::string(message) + "|"; };
        hooks.now = [this] { return clock; };
        realm = std::make_unique<bindings::Realm>(*document, *net::parse_url("https://example.test/page.html"), std::move(hooks));
        bindings::InputDriver::Host host;
        host.wait = [this](double ms) { clock += ms; };
        driver = std::make_unique<bindings::InputDriver>(*realm, std::move(host));
        html::parse_document_bytes_into(*document, std::string(html), realm.get());
        realm->document_parsed();
        realm->run_pending();
    }

    void run(std::string const& source)
    {
        realm->run(source, "<test>");
        realm->run_pending();
    }

    // The keys as testdriver's send_keys hands them over, typed to the end.
    // (An element that has not got the focus is given it first, its caret
    // after what it holds: these tests focus theirs and place the caret.)
    void keys(std::string const& id, std::string const& keys)
    {
        dom::Element* const element = find(*document, id);
        CHECK(element != nullptr);
        static int sequence = 0;
        std::string const name = std::to_string(++sequence);
        CHECK(driver->command("actions.element", element, name + ":0").value_or("?").empty());
        CHECK(driver->command("actions.keys", nullptr, name + "\n" + keys).value_or("?").empty());
        for (int guard = 0; guard < 1000 && driver->busy(); ++guard) {
            driver->step();
            realm->run_pending();
        }
        CHECK(!driver->busy());
    }

    static dom::Element* find(dom::Node& root, std::string const& id)
    {
        for (dom::Node* child : root.children()) {
            if (child->is_element()) {
                auto* const element = static_cast<dom::Element*>(child);
                if (dom::Attr const* const attribute = element->find_attribute("id"); attribute && attribute->value == id)
                    return element;
            }
            if (dom::Element* const found = find(*child, id))
                return found;
        }
        return nullptr;
    }

    std::string inner(std::string const& id) { return html::serialize_children(*find(*document, id)); }
};

// The script every page of these tests carries: what the editor and the
// field hear, written to the console.
constexpr std::string_view listeners = R"(<script>
function describe(range) {
    function node(n) { return n.nodeType == 3 ? '"' + n.data + '"' : n.nodeName.toLowerCase(); }
    return node(range.startContainer) + ":" + range.startOffset + "-" + node(range.endContainer) + ":" + range.endOffset;
}
for (const id of ["editor", "field", "number"]) {
    const element = document.getElementById(id);
    if (!element)
        continue;
    for (const type of ["keydown", "keypress", "beforeinput", "input", "change", "keyup"]) {
        element.addEventListener(type, event => {
            let said = id + " " + type;
            if (type.startsWith("key"))
                said += " " + event.key + (event.shiftKey ? " shift" : "");
            if (type == "beforeinput" || type == "input")
                said += " " + event.inputType + " " + JSON.stringify(event.data);
            if (type == "beforeinput" && id == "editor")
                said += " " + event.getTargetRanges().map(describe).join(",");
            console.log(said);
        });
    }
}
</script>)";

} // namespace

int main()
{
    // Text typed into an editing host: keydown, keypress, beforeinput with
    // the caret as its range, the letter put in, input, keyup.
    {
        Page page(std::string(R"(<div id="editor" contenteditable><p>ab</p></div>)") + std::string(listeners));
        page.run("document.getElementById('editor').focus(); getSelection().collapse(document.querySelector('p').firstChild, 2);");
        page.keys("editor", "c");
        CHECK_EQ(page.inner("editor"), std::string("<p>abc</p>"));
        CHECK_EQ(page.console, std::string("editor keydown c|editor keypress c|editor beforeinput insertText \"c\" \"ab\":2-\"ab\":2|"
                                           "editor input insertText \"c\"|editor keyup c|"));
    }
    // Backspace at the start of a paragraph: the range runs from the end of
    // what the paragraph before shows to the caret, past the spaces neither
    // line shows, and the two become one.
    {
        Page page(std::string(R"(<div id="editor" contenteditable><p>abc  </p><p>  def</p></div>)") + std::string(listeners));
        page.run("document.getElementById('editor').focus(); getSelection().collapse(document.querySelectorAll('p')[1].firstChild, 2);");
        page.keys("editor", "\xEE\x80\x83"); // U+E003, Backspace
        CHECK_EQ(page.inner("editor"), std::string("<p>abcdef</p>"));
        CHECK(page.console.find("editor beforeinput deleteContentBackward null \"abc  \":3-\"  def\":2|") != std::string::npos);
        CHECK(page.console.find("editor input deleteContentBackward null|") != std::string::npos);
    }
    // Backspace with nothing before the caret: beforeinput with the caret
    // as its range, nothing changed, no input.
    {
        Page page(std::string(R"(<div id="editor" contenteditable><p>abc</p></div>)") + std::string(listeners));
        page.run("document.getElementById('editor').focus(); getSelection().collapse(document.querySelector('p').firstChild, 0);");
        page.keys("editor", "\xEE\x80\x83");
        CHECK_EQ(page.inner("editor"), std::string("<p>abc</p>"));
        CHECK(page.console.find("editor beforeinput deleteContentBackward null \"abc\":0-\"abc\":0|") != std::string::npos);
        CHECK(page.console.find("editor input") == std::string::npos);
    }
    // Delete before a picture takes the picture, and a rule's Backspace the
    // spaces its line's end hid.
    {
        Page page(std::string(R"(<div id="editor" contenteditable><div>abc <hr>def</div></div>)") + std::string(listeners));
        page.run("document.getElementById('editor').focus(); getSelection().collapse(document.querySelector('hr').nextSibling, 0);");
        page.keys("editor", "\xEE\x80\x83");
        CHECK_EQ(page.inner("editor"), std::string("<div>abcdef</div>"));
        CHECK(page.console.find("editor beforeinput deleteContentBackward null \"abc \":3-div:2|") != std::string::npos);
    }
    // An empty item that is its list's only one: Backspace takes the list.
    {
        Page page(std::string(R"(<div id="editor" contenteditable><div><ul><li><br></li></ul></div></div>)") + std::string(listeners));
        page.run("document.getElementById('editor').focus(); getSelection().collapse(document.querySelector('li'), 0);");
        page.keys("editor", "\xEE\x80\x83");
        CHECK_EQ(page.inner("editor"), std::string("<div><br></div>"));
        CHECK(page.console.find("editor beforeinput deleteContentBackward null div:0-div:1|") != std::string::npos);
    }
    // A field: letters typed at its caret, Shift held for a capital, the
    // change told when it loses the focus and not before.
    {
        Page page(std::string(R"(<input id="field" value="ab"><input id="other">)") + std::string(listeners));
        page.keys("field", "c\xEE\x80\x88" "d"); // c, Shift held, d
        CHECK_EQ(page.console.find("change"), std::string::npos);
        CHECK(page.console.find("field beforeinput insertText \"c\"|field input insertText \"c\"|") != std::string::npos);
        CHECK(page.console.find("field keydown D shift|") != std::string::npos);
        page.console.clear();
        page.run("console.log(document.getElementById('field').value); document.getElementById('other').focus();");
        CHECK_EQ(page.console, std::string("abcD|field change|"));
    }
    // A number field: the arrow steps it by its step, with beforeinput,
    // input and change; stepUp() from a script moves it and says nothing.
    {
        Page page(std::string(R"(<input id="number" type="number" value="1.5" step="0.5" max="2.5">)") + std::string(listeners));
        page.keys("number", "\xEE\x80\x93"); // U+E013, ArrowUp
        CHECK(page.console.find("number beforeinput insertReplacementText \"2\"|number input insertReplacementText \"2\"|number change|") != std::string::npos);
        page.console.clear();
        page.run("const n = document.getElementById('number'); n.stepUp(5); console.log(n.value); n.stepDown(); console.log(n.value);");
        CHECK_EQ(page.console, std::string("2.5|2|"));
    }
    // A sequence of actions as testdriver's Actions serializes it: a key
    // held through another's press, the modifier seen by the page.
    {
        Page page(std::string(R"(<div id="editor" contenteditable><p>one two</p></div>)") + std::string(listeners));
        page.run("document.getElementById('editor').focus(); getSelection().collapse(document.querySelector('p').firstChild, 7);");
        std::string const actions = R"({"id": 900, "actions": [{"type": "key", "id": "keys", "actions": [)"
                                    R"({"type": "keyDown", "value": "\uE009"}, {"type": "keyDown", "value": "\uE003"},)"
                                    R"({"type": "keyUp", "value": "\uE003"}, {"type": "keyUp", "value": "\uE009"}]}]})";
        CHECK(page.driver->command("actions.run", nullptr, actions).value_or("?").empty());
        for (int guard = 0; guard < 100 && page.driver->busy(); ++guard) {
            page.driver->step();
            page.realm->run_pending();
        }
        CHECK_EQ(page.inner("editor"), std::string("<p>one&nbsp;</p>"));
        CHECK(page.console.find("editor beforeinput deleteWordBackward null \"one two\":4-\"one two\":7|") != std::string::npos);
        // A sequence the driver cannot read is refused, with the reason.
        CHECK(!page.driver->command("actions.run", nullptr, "{\"id\": 1, \"actions\": [{\"type\": \"gamepad\", \"actions\": []}]}").value_or("").empty());
    }

    return test::report("input driver");
}
