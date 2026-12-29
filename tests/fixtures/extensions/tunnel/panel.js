// What the panel's page asks of the browser about the proxy, said on the
// console for the test that reads it: a label, then the answer or the
// words it was refused with.
function say(label, asked)
{
    return asked.then(
        function (answer) { console.log(label + ":" + (typeof answer === "string" ? answer : JSON.stringify(answer === undefined ? null : answer)) + " (end)"); },
        function (error) { console.log(label + " refused:" + String(error && error.message || error) + " (end)"); });
}

// The settings in force, in a few words: their mode and how far this
// extension may decide them.
function brief(told)
{
    return told.value.mode + "/" + told.levelOfControl;
}

let heard = 0;
chrome.proxy.settings.onChange.addListener(function (told) {
    console.log("heard " + (++heard) + " change:" + brief(told) + " (end)");
});

// A proxy that asks to be signed in to is answered with these, in the
// listener's own time: after something it waited for, as an extension that
// looks its name and password up does. How often it was asked is counted.
let asked = 0;
chrome.webRequest.onAuthRequired.addListener(function (details, answer) {
    console.log("asked " + (++asked) + ":" + details.isProxy + " " + details.scheme + " " + details.realm + " " + details.challenger.host + " (end)");
    Promise.resolve().then(function () { answer({ authCredentials: { username: "tunnel", password: "key" } }); });
}, { urls: ["<all_urls>"] }, ["asyncBlocking"]);
