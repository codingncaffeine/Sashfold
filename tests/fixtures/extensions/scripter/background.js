const matches = ["file:///*"];
(async () => {
    const first = await browser.userScripts.register({
        matches, js: [{ file: "user.js" }], runAt: "document_end", scriptMetadata: { name: "first", list: [1, 2] },
    });
    await browser.userScripts.register({ matches, js: [{ code: "reportWorld(typeof ownName, metadataName);" }], runAt: "document_idle" });
    browser.test.assertThrows(() => browser.userScripts.register({ matches }), /Property "js" is required/, "no source");
    await browser.test.assertRejects(browser.userScripts.register({ matches: ["https://a.test/*"], js: [{ code: "" }] }),
        /Permission denied to register a user script for https:\/\/a\.test\/\*/, "a site it may not read");
    browser.test.onMessage.addListener(async () => {
        await first.unregister();
        await browser.test.assertRejects(first.unregister(), /User script already unregistered/, "twice");
        browser.test.sendMessage("unregistered");
    });
    browser.test.sendMessage("registered");
})();
