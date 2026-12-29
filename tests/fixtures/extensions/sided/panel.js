function keep()
{
    var note = document.getElementById("note").value;
    chrome.runtime.sendMessage({ note: note }).then(function (answer) {
        document.getElementById("out").textContent = "Kept: " + answer.kept + " (" + innerWidth + " wide)";
    });
}
document.getElementById("keep").addEventListener("click", keep);
document.getElementById("note").addEventListener("keydown", function (event) {
    if (event.key === "Enter")
        keep();
});
