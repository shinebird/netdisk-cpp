const assert = require("node:assert/strict");
const fs = require("node:fs");
const path = require("node:path");
const test = require("node:test");
const vm = require("node:vm");

const script = fs.readFileSync(path.join(__dirname, "../data/user/batchUploadFiles.js"), "utf8");
const profile = {method:"7z", codec:"zstd", minLevel:1, maxLevel:8, defaultLevel:5};

function page(local, remote) {
    const elements = new Map();
    function element(id) {
        if (!elements.has(id)) elements.set(id, {
            value:"", hidden:true, options:[], selectedIndex:0,
            addEventListener(name, fn) { this[name] = fn; },
            replaceChildren(...children) { this.options = children; },
            add(option) { this.options.push(option); }
        });
        return elements.get(id);
    }
    element("uploadHost").value = "receiver.test:443";
    element("username").value = "receiver-user";
    element("password").value = "receiver-password";
    const context = vm.createContext({
        URL, Option: class { constructor(text) { this.text = text; } },
        document:{getElementById:element}, prepareCompressLevelOption(){},
        localStorage:{getItem(key){return {username:"sender-user", Token:"sender-token"}[key];}},
        window:{alert(message){throw new Error(message);}},
        async fetch(url, options) {
            if (url === "/service/capabilities") {
                assert.equal(options.headers.Token,"sender-token");
                return {ok:true,json:async()=>local};
            }
            if (url.endsWith("/login")) {
                assert.equal(JSON.parse(options.body).username,"receiver-user");
                return {ok:true,json:async()=>({loginStatus:"success",Token:"receiver-token"})};
            }
            assert.equal(options.headers.Token,"receiver-token");
            return {ok:true,json:async()=>remote};
        }
    });
    vm.runInContext(script,context);
    return {element,context};
}

test("extended choices require both peers and use the intersection of levels", async () => {
    const cap = {batchUploadArchive:true,download:[profile]};
    const {element,context} = page(cap,{...cap,download:[{...profile,minLevel:3,maxLevel:4}]});
    await context.prepareUploadProfiles();
    await element("probeUpload").onclick();
    assert.equal(element("uploadProfile").hidden,false);
    assert.deepEqual(element("compressLevel").options.map(o=>o.text),[3,4]);
    element("uploadHost").input();
    assert.equal(element("uploadProfile").hidden,true);
});

test("legacy sender or receiver keeps legacy choices", async () => {
    for (const [local,remote] of [[{},{}],[{batchUploadArchive:true,download:[profile]},{}]]) {
        const {element,context} = page(local,remote);
        await context.prepareUploadProfiles();
        if (!element("probeUpload").hidden) await element("probeUpload").onclick();
        assert.equal(element("uploadProfile").hidden,true);
    }
});
