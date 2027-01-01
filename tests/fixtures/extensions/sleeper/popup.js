async function tell()
{
    console.log("now:" + await chrome.idle.queryState(60) + " by 5 minutes:" + await chrome.idle.queryState(300)
        + " heard:" + await chrome.runtime.sendMessage("heard") + " (end)");
}
