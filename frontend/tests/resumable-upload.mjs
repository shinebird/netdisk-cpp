import assert from 'node:assert/strict'
import {createHash,randomBytes} from 'node:crypto'
import {mkdtemp,readFile,rm,writeFile} from 'node:fs/promises'
import {tmpdir} from 'node:os'
import {join} from 'node:path'
import {openBrowser} from './edge.mjs'

const [origin,username]=process.argv.slice(2)
const password=process.env.NETDISK_TEST_PASSWORD
const root=await mkdtemp(join(tmpdir(),'netdisk-upload-'))
const sha=buffer=>createHash('sha256').update(buffer).digest('hex')
const file=(name,buffer)=>({name,buffer,mimeType:'application/octet-stream'})
const step=8388608
const {browser,close}=await openBrowser()
let page
try{
  const ctx=await browser.newContext({ignoreHTTPSErrors:true})
  const {Token}=await (await ctx.request.post(origin+'/login',{data:{username,password}})).json()
  assert.ok(Token)
  await ctx.addInitScript(({username,Token})=>{
    localStorage.setItem('username',username)
    localStorage.setItem('Token',Token)
    const send=XMLHttpRequest.prototype.send
    XMLHttpRequest.prototype.send=function(body){
      if((body instanceof File||body instanceof ArrayBuffer)&&this.timeout!==0)
        throw new Error('Unexpected file transfer timeout')
      return send.call(this,body)
    }
  },{username,Token})
  page=await ctx.newPage()
  const errors=[]
  page.setDefaultTimeout(15000)
  page.on('pageerror',e=>errors.push(e.message))
  let allow=true
  page.on('dialog',d=>allow?d.accept():d.dismiss())
  const task=f=>page.getByRole('article',{name:f.name,exact:true})
  const button=(f,name)=>task(f).getByRole('button',{name,exact:true})
  const phase=(f,text)=>task(f).getByText(text,{exact:true}).waitFor()
  const select=files=>page.locator('input[type=file]').setInputFiles(files)
  async function reselect(f){
    const wait=page.waitForEvent('filechooser')
    await button(f,'重新选择原文件').click()
    await (await wait).setFiles(f)
  }
  async function ready(){
    await page.getByLabel('目录路径').fill(root)
    await page.getByRole('button',{name:'转到',exact:true}).click()
    await page.locator('.crumb').filter({hasText:root}).waitFor()
    await page.getByText(/单个或多个文件可断点续传/).waitFor()
  }
  async function check(f){
    await phase(f,'上传成功')
    assert.equal(sha(await readFile(join(root,f.name))),sha(f.buffer))
  }
  const writes=[],starts=[],commits=[],aborts=[],lost=new Set()
  let block=false,release,entered
  let ordinary=0
  page.on('request',r=>{if(r.url().endsWith('/service/file/upload'))ordinary++})
  const hold=()=>{
    block=true
    return new Promise(resolve=>{entered=resolve})
  }
  await page.route('**/service/file/uploads/*',async route=>{
    const req=route.request(), op=req.url().split('/').at(-1)
    if(op==='begin')starts.push(req.postDataJSON())
    if(op==='write'){
      const h=req.headers(),offset=Number(h['upload-offset'])
      const body=req.postDataBuffer()
      assert.equal(h['upload-part-sha256'],sha(body))
      assert.equal(Number(h['upload-part-length']),body.length)
      writes.push([offset,body.length])
      if(block&&offset===step){
        block=false
        await new Promise(resolve=>{release=resolve;entered()})
        await route.abort().catch(()=>{})
        return
      }
    }
    if(op==='commit')commits.push(req.postDataJSON())
    if(op==='abort')aborts.push(req.postDataJSON())
    if(lost.delete(op)){
      const response=await route.fetch()
      assert.equal(response.status(),200)
      await route.abort()
    }else await route.continue()
  })
  await page.goto(origin+'/user/files')
  await ready()
  const group=[file('中文 空文件.txt',Buffer.alloc(0)),file('短尾.bin',randomBytes(377)),
    file('多段.bin',randomBytes(step*2+377))]
  await select(group)
  for(const f of group)await check(f)
  assert.deepEqual(writes,[[0,377],[0,step],[step,step],[step*2,377]])
  assert.deepEqual(commits.map(c=>c.sha256),group.map(f=>sha(f.buffer)))
  assert.ok(starts.every(s=>s.digestMode==='STREAMING'&&!s.confirmed&&!s.sha256))
  console.log('PASS empty, multiple, Unicode, 8 MiB boundaries, tail, part and file digests')
  const retry=file('丢失响应.bin',randomBytes(step+377))
  for(const op of ['begin','write','commit'])lost.add(op)
  await select(retry)
  await check(retry)
  assert.equal(lost.size,0)
  assert.deepEqual(starts.at(-2),starts.at(-1))
  assert.deepEqual(writes.slice(-2),[[0,step],[step,377]])
  assert.equal(commits.length,4)
  console.log('PASS lost begin, write and commit acknowledgements')
  const interrupted=file('暂停.bin',randomBytes(step+377))
  let waiting=hold()
  await select(interrupted)
  await waiting
  await button(interrupted,'暂停').click()
  await phase(interrupted,'已暂停')
  release()
  await button(interrupted,'继续').click()
  await check(interrupted)
  assert.deepEqual(writes.slice(-3),[[0,step],[step,377],[step,377]])
  console.log('PASS pause, continue from confirmed offset')
  const reload=file('刷新.bin',randomBytes(step+377))
  waiting=hold()
  await select(reload)
  await waiting
  await button(reload,'暂停').click()
  await phase(reload,'已暂停')
  release()
  const stored=await page.evaluate(async()=>{
    const db=await new Promise(resolve=>{
      const open=indexedDB.open('netdisk-uploads')
      open.onsuccess=()=>resolve(open.result)
    })
    const data=await new Promise(resolve=>{
      const req=db.transaction('tasks').objectStore('tasks').getAll()
      req.onsuccess=()=>resolve(req.result)
    })
    db.close()
    return data
  })
  assert.equal(stored.length,1)
  assert.equal(stored[0].offset,step)
  assert.ok(Object.values(stored[0]).every(v=>typeof v!=='object'&&v!==Token))
  await page.reload()
  await ready()
  const count=writes.length
  await reselect(file(reload.name,randomBytes(reload.buffer.length)))
  await phase(reload,'文件前缀不一致，请重新选择原文件')
  assert.equal(writes.length,count)
  await page.setViewportSize({width:390,height:844})
  assert.ok(await page.evaluate(()=>document.documentElement.scrollWidth<=innerWidth))
  await reselect(reload)
  await check(reload)
  assert.deepEqual(writes.slice(count),[[step,377]])
  console.log('PASS reload, metadata-only persistence, mismatch, reselect, mobile width')
  const cancel=file('放弃.bin',randomBytes(step+1))
  waiting=hold()
  await select(cancel)
  await waiting
  await button(cancel,'取消上传').click()
  release()
  await phase(cancel,'已取消')
  assert.equal(aborts.length,1)
  await assert.rejects(readFile(join(root,cancel.name)),{code:'ENOENT'})
  const duplicate=file('同名.txt',Buffer.from('new content'))
  const dest=join(root,duplicate.name)
  await writeFile(dest,'old')
  allow=false
  await select(duplicate)
  await phase(duplicate,'已跳过')
  assert.equal(await readFile(dest,'utf8'),'old')
  await page.getByRole('button',{name:'清除已结束'}).click()
  allow=true
  await select(duplicate)
  await check(duplicate)
  assert.notEqual(starts.at(-2).requestId,starts.at(-1).requestId)
  assert.equal(starts.at(-1).confirmed,true)
  console.log('PASS explicit abort, skip, confirmed overwrite')

  // No browser record: a different client already confirmed a nonstandard prefix.
  const external=file('其他客户端.bin',randomBytes(2049))
  const part=external.buffer.subarray(0,701)
  const api=origin+'/service/file/uploads/'
  const headers={username,Token}
  const begin=await ctx.request.post(api+'begin',{headers,data:{
    requestId:randomBytes(16).toString('hex'),directory:root,fileName:external.name,
    fileSize:String(external.buffer.length),digestMode:'PRECOMPUTED',sha256:sha(external.buffer)
  }})
  assert.ok(begin.ok())
  const {uploadId}=await begin.json()
  const segment=await ctx.request.post(api+'write',{headers:{...headers,'Upload-Id':uploadId,
    'Upload-Offset':'0','Upload-Part-SHA256':sha(part)},data:part})
  assert.ok(segment.ok())
  await page.reload()
  await ready()
  await phase(external,'服务器任务，请选择原文件继续')
  await reselect(external)
  await check(external)
  assert.deepEqual(writes.at(-1),[701,1348])
  assert.equal(commits.at(-1).uploadId,uploadId)
  console.log('PASS server discovery, PRECOMPUTED, arbitrary offset and original upload ID')

  const guarded=file('锁与回执.bin',randomBytes(377))
  const other=await ctx.newPage()
  await other.goto(origin+'/user/files')
  await other.evaluate(()=>new Promise(resolve=>{
    void navigator.locks.request('netdisk-upload:'+localStorage.getItem('username'),()=>
      new Promise(release=>{window.release=release;resolve()}))
  }))
  const before=starts.length
  await select(guarded)
  await phase(guarded,'另一个标签页正在上传，请稍后重试')
  assert.equal(starts.length,before)
  await other.close()
  // Closing a renderer can finish before the browser process releases its lock.
  await page.evaluate(()=>navigator.locks.request('netdisk-upload:'+localStorage.getItem('username'),()=>{}))
  await page.route('**/service/file/uploads/commit',async route=>{
    const r=await route.fetch()
    const receipt=await r.json()
    await route.fulfill({json:{...receipt,sha256:'0'.repeat(64)}})
  },{times:1})
  await button(guarded,'继续').click()
  await phase(guarded,'无法核实上传回执，请核对目标文件')
  const sent=writes.length
  await page.reload()
  await ready()
  await phase(guarded,'已核实上传回执')
  assert.equal(writes.length,sent)
  assert.equal(sha(await readFile(join(root,guarded.name))),sha(guarded.buffer))
  const slots=page.getByLabel('同时上传文件数')
  assert.equal(await slots.inputValue(),'1')
  await slots.selectOption('2')
  const pair=[file('并行一.bin',randomBytes(16473)),file('并行二.bin',randomBytes(377))]
  let unlock,first
  const barrier=new Promise(resolve=>{unlock=resolve})
  const pending=page.waitForRequest(r=>r.url().endsWith('/uploads/begin'))
  await page.route('**/service/file/uploads/begin',async route=>{
    await barrier
    await route.fallback()
  },{times:1})
  try{
    await select(pair)
    first=(await pending).postDataJSON().fileName
    assert.ok(pair.some(f=>f.name===first))
    await check(pair.find(f=>f.name!==first))
  }finally{unlock()}
  await check(pair.find(f=>f.name===first))
  console.log('PASS two upload slots with independent progress and SHA-256')
  assert.equal(ordinary,0)
  assert.deepEqual(errors,[])
  console.log('PASS tab lock, rejection of altered receipt, recovery without repost or legacy fallback')
}catch(e){
  if(page&&!page.isClosed())console.error((await page.locator('main').innerText()).slice(0,700))
  throw e
}finally{
  try{await close()}
  finally{await rm(root,{recursive:true,force:true,maxRetries:5})}
}
