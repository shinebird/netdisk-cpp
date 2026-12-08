const assert = require("node:assert/strict");
const {readFileSync} = require("node:fs");
const path = require("node:path");
const vm = require("node:vm");
const {test} = require("node:test");

function openPage(check, confirm)
{
    const requests = [], alerts = [], checks = [], refreshes = [];
    class Request
    {
        headers = {};
        upload = {};
        open(method, path) { assert.deepEqual([method, path], ["POST", "/service/file/upload"]); }
        setRequestHeader(name, value) { this.headers[name] = value; }
        send(file) { this.file = file; requests.push(this); }
        finish(text, status = 200) { this.status = status; this.responseText = text; this.onload(); }
    }
    const context = vm.createContext({XMLHttpRequest: Request,
        window: {btoa, localStorage: {getItem: name => name}, confirm, alert: msg => alerts.push(msg)},
        fetch: async (url, options) => {
            assert.equal(url, "/service/file/checkFileExists");
            checks.push(JSON.parse(options.body).path);
            return {status: 200, json: async () => check};
        }});
    vm.runInContext(readFileSync(path.join(__dirname, "../data/user/files.js"), "utf8"), context);
    context.getFileInfos = directory => refreshes.push(directory);
    const start = (...names) => {
        vm.runInContext('currentPath = "D:/dir"', context);
        return context.uploadFile({target: {files: names.map(name => ({name, size: 3, slice: () => "abc"}))}});
    };
    return {requests, alerts, checks, refreshes, start};
}
const tick = () => new Promise(resolve => setImmediate(resolve));

test("legacy headers, precheck path, racing conflict and delayed completion", async () => {
    const page = openPage(false, () => true);
    const pending = page.start("测试+a.txt");
    await tick();
    assert.deepEqual(page.checks, ["D:/dir/测试+a.txt"]);
    assert.deepEqual(page.alerts, []);
    assert.equal(page.requests[0].headers.Token, "Token");
    const first = JSON.parse(page.requests[0].headers.info);
    assert.equal(decodeURIComponent(atob(first.fileName)), "测试+a.txt");
    assert.equal(decodeURIComponent(atob(first.path)), "D:/dir");
    assert.equal(first.confirmed, false);
    page.requests[0].finish("false");
    await tick();
    assert.deepEqual(page.alerts, []);
    assert.deepEqual(JSON.parse(page.requests[1].headers.info), {...first, confirmed: true});
    page.requests[1].finish("true");
    await pending;
    assert.deepEqual(page.refreshes, ["D:/dir"]);
    assert.deepEqual(page.alerts, ["上传成功"]);
});

test("multiple files wait for success, cancellation and failure", async () => {
    const page = openPage(true, prompt => !prompt.includes("skip"));
    const pending = page.start("ok", "skip", "error");
    await tick();
    assert.equal(page.requests.length, 2);
    page.requests[0].finish("true");
    await tick();
    assert.deepEqual(page.alerts, []);
    page.requests[1].finish("server error", 500);
    await pending;
    assert.deepEqual(page.alerts, ["上传完成：成功 1，跳过 1，失败 1"]);
});
