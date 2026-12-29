// What the sidebar's page asks of the browser about containers, said on
// the console for the test that reads it: a label, then the answer or the
// words it was refused with.
function say(label, asked)
{
    return asked.then(
        function (answer) { console.log(label + ":" + (typeof answer === "string" ? answer : JSON.stringify(answer === undefined ? null : answer)) + " (end)"); },
        function (error) { console.log(label + " refused:" + String(error && error.message || error) + " (end)"); });
}

// A container in a few words.
function brief(one)
{
    return one.name + "=" + one.cookieStoreId + "/" + one.color + one.colorCode + "/" + one.icon;
}

let heard = 0;
for (const name of ["onCreated", "onUpdated", "onRemoved"]) {
    browser.contextualIdentities[name].addListener(function (change) {
        console.log("heard " + (++heard) + " " + name + ":" + brief(change.contextualIdentity) + " (end)");
    });
}
