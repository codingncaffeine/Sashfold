// The popup hears of changes the background makes.
chrome.storage.onChanged.addListener(function (changes, area) {
    console.log("popup heard:" + area + ":" + Object.keys(changes).join(","));
});
