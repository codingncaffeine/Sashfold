// What the sidebar's own page asks of the browser about the sidebar, said
// on the console for the test that reads it.
function tell(name, details)
{
    return browser.sidebarAction[name](details).then(
        function (answer) { console.log(name + ":" + JSON.stringify(answer === undefined ? null : answer)); },
        function (error) { console.log(name + " refused:" + String(error && error.message || error)); });
}
