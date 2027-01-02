// What a script of the extension's own sends, and what a user script sends,
// are heard by two events: each answers with which it was.
chrome.runtime.onMessage.addListener((message, sender, reply) => {
    // (What a service worker's own names say it is.)
    if (message.hello === "worker")
        reply(typeof localStorage + ":" + typeof sessionStorage + ":" + (self instanceof ServiceWorkerGlobalScope) + ":" + typeof importScripts);
    else if (message.hello !== undefined && message.hello !== "parse")
        reply("own:" + message.hello);
});
chrome.runtime.onUserScriptMessage.addListener((message, sender, reply) => {
    reply("user:" + message.hello + ":" + (sender.tab ? "tab" : "no tab") + ":" + ("userScript" in sender));
});

// Its entries for the menu a right-click opens, made once, when it is
// installed; and what each choice told it, kept where its pages can read it.
chrome.runtime.onInstalled.addListener(() => {
    chrome.contextMenus.create({ id: "page-item", title: "Toolbox: note this page" });
    chrome.contextMenus.create({ id: "elsewhere", title: "Only at example", documentUrlPatterns: ["https://example.com/*"] });
    chrome.contextMenus.create({ id: "words", title: "Look up \"%s\"", contexts: ["selection"] });
    chrome.contextMenus.create({ id: "link-parent", title: "Toolbox &link", contexts: ["link"] });
    chrome.contextMenus.create({ id: "remember", parentId: "link-parent", title: "Remember link" });
    chrome.contextMenus.create({ id: "rule", parentId: "link-parent", type: "separator" });
    chrome.contextMenus.create({ id: "marked", parentId: "link-parent", type: "checkbox", title: "Marked" });
    chrome.contextMenus.create({ id: "hidden", parentId: "link-parent", title: "Hidden", visible: false });
    chrome.contextMenus.create({ id: "page-item", title: "Again" }, () => {
        chrome.storage.local.set({ twice: chrome.runtime.lastError ? chrome.runtime.lastError.message : "made twice" });
    });
});
chrome.contextMenus.onClicked.addListener((info, tab) => {
    const last = name => (name ? name.split("/").pop().slice(0, 24) : name);
    chrome.storage.local.set({ chosen: JSON.stringify([info.menuItemId, info.parentMenuItemId, last(info.pageUrl), last(info.linkUrl), info.selectionText,
        info.editable, info.wasChecked, info.checked, typeof tab.id]), chosenIn: tab.status });
});

// What its page asks of it, which a page could do itself and a service
// worker cannot: a document parsed, in a document of its own shown nowhere.
chrome.runtime.onMessage.addListener((message, sender, reply) => {
    if (message.hello !== "parse")
        return false;
    chrome.offscreen.createDocument({ url: "offscreen.html", reasons: [chrome.offscreen.Reason.DOM_PARSER], justification: "to read a document" })
        .then(() => chrome.runtime.sendMessage({ parse: message.markup }))
        .then(found => chrome.runtime.getContexts({ contextTypes: ["OFFSCREEN_DOCUMENT"] }).then(contexts => reply(found + ":" + contexts.length)),
            error => reply("failed: " + error.message));
    return true;
});

// What became of its notices, kept where its pages can read it.
chrome.notifications.onClicked.addListener(name => chrome.storage.local.set({ pressed: name }));
chrome.notifications.onClosed.addListener((name, byUser) => chrome.storage.local.set({ closed: name + ":" + byUser }));
