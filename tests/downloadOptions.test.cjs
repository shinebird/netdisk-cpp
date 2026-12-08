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
        if (!elements.has(id)) elements.set(id, {hidden:true, replaceChildren(){}, add(){}});
        return elements.get(id);
    }
    const context = vm.createContext({URLSearchParams, fetch:response,
        localStorage: {getItem:k => values.get(k),setItem:(k,v) => values.set(k,v)},
        document:{getElementById:element,querySelector:element}, Option:class {}});
    for (const name of ["constants.js","downloadOptions.js"])
        vm.runInContext(readFileSync(path.join(__dirname,"../data/user",name),"utf8"),context);
    await context.detectDownloadOptions();
    return {params:new URLSearchParams(context.downloadParameters()),visible:!element("downloadOptions").hidden};
}

test("legacy HTTP, login page, and probe failure use only legacy parameters",async () =>
{
    for (const response of [async()=>({ok:false,status:404}),async()=>({ok:true,json:async()=>{throw Error();}}),
        async()=>{throw Error();}, async()=>({ok:true,json:async()=>({version:2})})])
    {
        const {params,visible}=await openPage(response);
        assert.equal(params.get("compressMethod"),"zip");
        assert.equal(params.has("codec"),false);
        assert.equal(visible,false);
    }
});

test("capable server enables and validates per-download settings",async () =>
{
    const {params,visible}=await openPage(async()=>({ok:true,json:async()=>({version:1,
        download:[{method:"zip",codec:"zstd",minLevel:1,maxLevel:9,defaultLevel:4}]})}));
    assert.equal(visible,true);
    assert.equal(params.get("codec"),"zstd");
    assert.equal(params.get("level"),"5");
});
