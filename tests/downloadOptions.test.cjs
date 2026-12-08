const assert = require("node:assert/strict");
const {readFileSync} = require("node:fs");
const path = require("node:path");
const vm = require("node:vm");
const {test} = require("node:test");

async function openPage(response)
{
    const values = new Map([["downloadProfile", JSON.stringify({method:"zip",codec:"zstd",level:5})],
        ["compressOptions",JSON.stringify({selectedMethod:"lz4"})]]);
    const elements = new Map();
    function element(id)
    {
        if (!elements.has(id)) elements.set(id, {hidden:id.startsWith("download"), style:{},
            replaceChildren(){}, add(){}, setAttribute(key,value){this[key]=value;},
            removeAttribute(key){delete this[key];}});
        return elements.get(id);
    }
    const context = vm.createContext({URLSearchParams, fetch:response,
        localStorage: {getItem:k => values.get(k),setItem:(k,v) => values.set(k,v)},
        document:{getElementById:element,getElementsByClassName:() => [null,element("batch")]}, Option:class {}});
    for (const name of ["constants.js","downloadOptions.js","files.js"])
        vm.runInContext(readFileSync(path.join(__dirname,"../data/user",name),"utf8"),context);
    await context.detectDownloadOptions();
    context.showBatchDownloadZipLink("t+&", "user name", "a+/=");
    const href = element("downloadZip").href;
    const batch = href && new URL(href, "https://localhost");
    if (batch)
    {
        assert.equal(batch.pathname, "/service/file/batchDownload/zip");
        for (const [key,value] of Object.entries({token:"t+&",username:"user name",path:"a+/="}))
            assert.equal(batch.searchParams.get(key),value);
    }
    assert.equal(element("batch").style.display,batch ? "block" : "none");
    return {params:new URLSearchParams(context.downloadParameters()),batch:batch?.searchParams,
        legacy:!element("legacyDownloadMethod").hidden,visible:!element("downloadOptions").hidden};
}

test("legacy HTTP, login page, and probe failure use only legacy parameters",async () =>
{
    for (const response of [async()=>({ok:false,status:404}),async()=>({ok:true,json:async()=>{throw Error();}}),
        async()=>{throw Error();}, async()=>({ok:true,json:async()=>({version:2})})])
    {
        const {params,visible,batch,legacy}=await openPage(response);
        assert.equal(params.get("compressMethod"),"zip");
        assert.equal(params.has("codec"),false);
        assert.equal(visible,false);
        assert.equal(legacy,true);
        assert.equal(batch.get("compressMethod"),"zip");
        assert.equal(batch.has("codec"),false);
    }
});

test("capable server enables and validates per-download settings",async () =>
{
    const {params,visible,batch}=await openPage(async()=>({ok:true,json:async()=>({version:1,
        download:[{method:"zip",codec:"zstd",minLevel:1,maxLevel:9,defaultLevel:4}]})}));
    assert.equal(visible,true);
    assert.equal(params.get("codec"),"zstd");
    assert.equal(params.get("level"),"5");
    assert.equal(batch,undefined);
});

test("batch-capable server uses the selected codec and level for batch archives",async () =>
{
    const {batch,legacy}=await openPage(async()=>({ok:true,json:async()=>({version:1,batchDownloadArchive:true,
        download:[{method:"zip",codec:"zstd",minLevel:1,maxLevel:9,defaultLevel:4}]})}));
    assert.equal(legacy,false);
    assert.equal(batch.get("compressMethod"),"zip");
    assert.equal(batch.get("codec"),"zstd");
    assert.equal(batch.get("level"),"5");
    assert.equal(batch.has("useZip"),false);
});
