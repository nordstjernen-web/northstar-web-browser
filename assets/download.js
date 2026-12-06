/* Label the home page's download button for the visitor's system.
   Runs only in the browser: it reads what the browser says about its
   platform and changes one link; it sends nothing anywhere. When the
   system is unknown or has no direct build (iPhone, iPad, ChromeOS, an
   Intel Mac, ARM Linux), the button keeps going to download.html. */
(function () {
  "use strict";

  /* Returns "windows", "mac", "linux", "android" or null. `arch` is the
     CPU family from User-Agent Client Hints ("arm", "x86") when known. */
  function detect(nav, arch) {
    var ua = nav.userAgent || "";
    var p = nav.platform || "";
    var hint = (nav.userAgentData && nav.userAgentData.platform) || "";
    if (/Android/i.test(ua) || /Android/i.test(hint)) return "android";
    if (/iPhone|iPad|iPod/i.test(ua) || /iPhone|iPad|iPod/i.test(p)) return null;
    if (/CrOS/i.test(ua) || /Chrome ?OS/i.test(hint)) return null;
    if (/Windows/i.test(ua) || /^Win/i.test(p) || /Windows/i.test(hint)) return "windows";
    if (/Mac OS X|Macintosh/i.test(ua) || /^Mac/i.test(p) || /macOS/i.test(hint)) {
      /* iPadOS presents itself as a Mac; a touch screen gives it away. */
      if (nav.maxTouchPoints > 1) return null;
      /* The .dmg is Apple silicon only: skip it when the browser says Intel. */
      if (arch === "x86") return null;
      return "mac";
    }
    if (/Linux/i.test(ua) || /Linux/i.test(p) || /Linux/i.test(hint)) {
      /* The AppImage is x86_64 only. */
      if (arch === "arm" || /aarch64|arm64|armv[0-9]/i.test(ua + " " + p)) return null;
      return "linux";
    }
    return null;
  }

  /* The four browsers end their default user agent with a product token:
     Nordstjernen/1.0, Northstar/1.0, Southstar/1.0 or Weststar/1.0. */
  function family(ua) {
    var m = /\b(Nordstjernen|Northstar|Southstar|Weststar)\/\d/.exec(ua || "");
    return m ? m[1] : null;
  }

  if (typeof document === "undefined") {   /* loaded by the test script */
    if (typeof module !== "undefined") module.exports = { detect: detect, family: family };
    return;
  }

  /* Already running one of them: thank the visitor instead of offering
     the download. */
  var own = family(navigator.userAgent);
  if (own) {
    var cta = document.querySelector(".hero-cta");
    if (cta) {
      var note = document.createElement("p");
      note.className = "hero-thanks";
      note.setAttribute("role", "status");
      note.textContent = "★ You are running " + own + ", thank you!";
      cta.parentNode.replaceChild(note, cta);
    }
    return;
  }

  function apply(arch) {
    var a = document.getElementById("dl-main");
    if (!a) return;
    var os = detect(navigator, arch);
    if (!os || !a.dataset[os]) return;
    a.href = a.dataset[os];
    var label = a.dataset["label" + os.charAt(0).toUpperCase() + os.slice(1)];
    if (label) a.querySelector(".dl-label").textContent = label;
    a.dataset.os = os;
  }

  var uad = navigator.userAgentData;
  if (uad && uad.getHighEntropyValues) {
    uad.getHighEntropyValues(["architecture"]).then(
      function (v) { apply(v.architecture || null); },
      function () { apply(null); });
  } else {
    apply(null);
  }
})();
