function on(id, what)
{
    document.getElementById(id).addEventListener("click", function () {
        what().then(
            function (answer) { console.log(id + ":" + answer + " (end)"); },
            function (error) { console.log(id + " failed:" + error.message + " (end)"); });
    });
}
var more = { permissions: ["bookmarks"], origins: ["https://www.example.org/*"] };
on("more", function () { return chrome.permissions.request(more); });
on("quiet", function () { return chrome.permissions.request({ permissions: ["alarms"] }); });
on("never", function () { return chrome.permissions.request({ permissions: ["history"] }); });
on("back", function () { return chrome.permissions.remove(more); });
on("own", function () { return chrome.permissions.remove({ permissions: ["storage"] }); });
function tell()
{
    Promise.all([chrome.permissions.getAll(), chrome.permissions.contains(more), chrome.runtime.sendMessage({})]).then(function (all) {
        console.log("has:" + JSON.stringify(all[0]) + ":" + all[1] + " heard:" + all[2] + " (end)");
    });
}
