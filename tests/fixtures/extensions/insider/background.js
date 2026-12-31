browser.test.onMessage.addListener((word, number) => {
    browser.test.assertEq("greeting", word, "the word sent");
    browser.test.sendMessage("heard", number + 1);
});
browser.test.assertEq(null, browser.runtime.lastError, "no error is null");
browser.test.assertEq(undefined, browser.alarms, "an API not asked for is not there");
