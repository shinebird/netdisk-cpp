'use strict';

let downloadProfiles = [];
let batchDownloadArchive = true; // Java servers serve the legacy batch route without a capability document.

function legacyDownloadOptions()
{
    let saved;
    try { saved = JSON.parse(localStorage.getItem("compressOptions")); } catch {}
    const options = JSON.parse(JSON.stringify(defaultCompressOptions));
    if (Object.hasOwn(defaultCompressOptions, saved?.selectedMethod) &&
        typeof defaultCompressOptions[saved.selectedMethod] === "object")
        options.selectedMethod = saved.selectedMethod;
    for (const [method, defaults] of Object.entries(defaultCompressOptions))
    {
        if (typeof defaults !== "object") continue;
        const level = saved?.[method]?.selectedLevel;
        if (Number.isInteger(level) && level >= defaults.minLevel && level <= defaults.maxLevel)
            options[method].selectedLevel = level;
    }
    return options;
}

function validDownloadProfile(profile)
{
    return typeof profile?.method === "string" && /^[a-z0-9]+$/.test(profile.method) &&
        typeof profile.codec === "string" && /^[a-z0-9]*$/.test(profile.codec) &&
        [profile.minLevel, profile.defaultLevel, profile.maxLevel].every(Number.isSafeInteger) &&
        profile.minLevel <= profile.defaultLevel && profile.defaultLevel <= profile.maxLevel &&
        profile.maxLevel - profile.minLevel <= 128;
}

function downloadChoice()
{
    let saved;
    try { saved = JSON.parse(localStorage.getItem("downloadProfile")); } catch {}
    const legacy = legacyDownloadOptions();
    const profile = downloadProfiles.find(p => p.method === saved?.method && p.codec === saved.codec)
        ?? downloadProfiles.find(p => p.method === legacy.selectedMethod) ?? downloadProfiles[0];
    if (!profile) return {method: legacy.selectedMethod, level: legacy[legacy.selectedMethod].selectedLevel};
    const level = profile.method === saved?.method && profile.codec === saved.codec ? saved.level :
        legacy[profile.method]?.selectedLevel;
    return {method: profile.method, codec: profile.codec,
        level: Number.isInteger(level) && level >= profile.minLevel && level <= profile.maxLevel ? level : profile.defaultLevel};
}

function archiveParameters()
{
    const choice = downloadChoice();
    const params = new URLSearchParams({compressMethod: choice.method, level: choice.level});
    if (choice.codec) params.set("codec", choice.codec);
    return params;
}

function downloadParameters()
{
    const params = archiveParameters();
    params.set("useZip", "true");
    return params.toString();
}

function renderDownloadOptions()
{
    const select = document.getElementById("downloadProfile");
    const level = document.getElementById("downloadLevel");
    const choice = downloadChoice();
    select.replaceChildren(...downloadProfiles.map((p, i) =>
        new Option(p.codec ? p.method.toUpperCase() + " / " + p.codec : p.method.toUpperCase(), i)));
    select.selectedIndex = downloadProfiles.findIndex(p => p.method === choice.method && p.codec === choice.codec);
    const profile = downloadProfiles[select.selectedIndex];
    level.replaceChildren();
    for (let i = profile.minLevel; i <= profile.maxLevel; ++i) level.add(new Option(i, i));
    level.value = choice.level;
    level.disabled = profile.minLevel === profile.maxLevel;
    document.getElementById("downloadOptions").hidden = false;
    document.getElementById("downloadLevelOptions").hidden = false;
}

function saveDownloadOptions(methodChanged)
{
    const profile = downloadProfiles[document.getElementById("downloadProfile").selectedIndex];
    if (!profile) return;
    const level = methodChanged ? profile.defaultLevel : Number(document.getElementById("downloadLevel").value);
    localStorage.setItem("downloadProfile", JSON.stringify({method: profile.method, codec: profile.codec, level}));
    renderDownloadOptions();
}

async function detectDownloadOptions()
{
    localStorage.setItem("compressOptions", JSON.stringify(legacyDownloadOptions()));
    try
    {
        const response = await fetch("/service/capabilities", {headers: {
            username: localStorage.getItem("username"), Token: localStorage.getItem("Token")
        }, cache: "no-store"});
        if (!response.ok) return;
        const info = await response.json();
        if (info.version !== 1 || !Array.isArray(info.download) || !info.download.length ||
            !info.download.every(validDownloadProfile)) return;
        downloadProfiles = info.download;
        batchDownloadArchive = info.batchDownloadArchive === true;
        renderDownloadOptions();
        document.getElementById("legacyDownloadMethod").hidden = true;
        document.getElementById("legacyDownloadLevel").hidden = true;
    }
    catch { /* Older servers can return their HTML login or error page. */ }
}
