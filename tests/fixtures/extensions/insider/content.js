// Each line is one thing found; the page's own script adds what it can see.
const found = [];
const say = (name, value) => found.push(name + "=" + value);
const page = window.wrappedJSObject;

say("own", typeof window.settings);
say("theirs", page.settings.color);
page.settings.color = "green";
page.settings.list.push("two");
say("list", page.settings.list.join("+"));
say("node", page.document.body !== undefined && XPCNativeWrapper(page.document) === document);
say("expando", document.body.expando + ":" + document.body.wrappedJSObject.expando);
say("added", page.add(2, 3));
try {
    page.fail();
} catch (error) {
    say("thrown", error.message);
}

const { getFrameId, getDocumentId } = browser.runtime;
say("place", [getFrameId(window), getFrameId(window.top), getFrameId(document.createElement("iframe")), /^[0-9A-F]{32}$/.test(getDocumentId(window))].join(":"));

// Functions and objects made for the page.
exportFunction((a, b) => a * b, window, { defineAs: "times" });
exportFunction(() => { throw new Error("a secret of the extension"); }, window, { defineAs: "broken" });
exportFunction(options => options.wanted, window, { defineAs: "readWanted" });
page.given = cloneInto({ deep: { numbers: [1, 2, 3] }, call() { return "called"; } }, window, { cloneFunctions: true });
createObjectIn(window, { defineAs: "empty" });
try {
    cloneInto({ call() {} }, window);
} catch (error) {
    say("refused", error.message);
}
// An object of the extension's own, handed over as it is: the page is given
// nothing it could reach the extension by.
page.leaked = { secret: "kept" };
say("back", page.leaked.secret);

page.look();
say("page", document.documentElement.getAttribute("data-seen"));
browser.test.sendMessage("found", found.join(" "));
