browser.test.onMessage.addListener((word, number) => {
    browser.test.assertEq("greeting", word, "the word sent");
    browser.test.sendMessage("heard", number + 1);
});
browser.test.assertEq(null, browser.runtime.lastError, "no error is null");
browser.test.assertEq(undefined, browser.alarms, "an API not asked for is not there");

// What is stored comes back as what it was, and not as JSON would have it;
// what cannot be stored is refused, and so is what an administrator never set.
(async () => {
    const { storage, downloads } = browser;
    const kept = { when: new Date(86400000), map: new Map([["a", 1]]), none: undefined, list: [1, , 3], plain: { a: [1, "b", null] } };
    await storage.local.set(kept);
    const back = await storage.local.get({ when: 0, map: 0, plain: 0, list: 0, missing: new Date(5) });
    const why = call => call.then(() => "no error", error => error.message);
    let thrown = "";
    try {
        downloads.download({});
    } catch (error) {
        thrown = error.message;
    }
    browser.test.sendMessage("kept", [
        back.when instanceof Date && back.when.getTime(), back.map instanceof Map && back.map.get("a"), JSON.stringify(back.plain),
        back.list.length, 1 in back.list, back.missing.getTime(), "none" in back,
        await why(storage.local.set({ bad: () => 1 })), await why(storage.sync.set({ big: "x".repeat(9000) })), await why(storage.managed.get()),
        thrown, typeof downloads.open, await why(downloads.removeFile(5)),
    ].join("|"));
})();
