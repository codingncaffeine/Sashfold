// A sign-in begun, and how it ended said on the console for the test that
// reads it; `ended` says how many have ended since `mark`.
var count = 0;
var marked = 0;
function flow(details)
{
    chrome.identity.launchWebAuthFlow(details).then(
        function (address) { ++count; console.log("back at:" + address + " (end)"); },
        function (error) { ++count; console.log("refused:" + error.message + " (end)"); });
}
function mark()
{
    marked = count;
}
function ended()
{
    console.log("ended since the mark:" + (count - marked) + " (end)");
}
