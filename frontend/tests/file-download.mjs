import assert from 'node:assert/strict'
import {readFile} from 'node:fs/promises'
import {join} from 'node:path'
import {openBrowser} from './edge.mjs'

const [origin,interrupted,folder]=process.argv.slice(2)
const username='user',password=process.env.NETDISK_TEST_PASSWORD
const {browser,close}=await openBrowser()
const icon='/service/preview/fileIcon',prepare='/service/file/download/prepare'
const save=/\/service\/file\/download\/save\/[a-f0-9]{32}$/
const image='图片 +#.png',empty='空文件.txt',large='中断.bin'
const path=name=>join(folder,name).replaceAll('\\','/')
try{
  const ctx=await browser.newContext({ignoreHTTPSErrors:true,viewport:{width:390,height:844},hasTouch:true})
  const {Token}=await (await ctx.request.post(origin+'/login',{data:{username,password}})).json()
  assert.ok(Token)
  await ctx.addInitScript(({username,Token})=>{
    localStorage.setItem('username',username)
    localStorage.setItem('Token',Token)
    window.released=[]
    const revoke=URL.revokeObjectURL
    URL.revokeObjectURL=url=>{window.released.push(url);revoke(url)}
  },{username,Token})
  const page=await ctx.newPage()
  page.setDefaultTimeout(15000)
  const errors=[],requests=[]
  page.on('pageerror',e=>errors.push(e.message))
  page.on('request',req=>requests.push(req))
  const button=name=>page.getByRole('button',{name,exact:true})
  const open=async base=>{
    await page.goto(base+'/user/files')
    await page.getByLabel('目录路径').fill(folder)
    await button('转到').click()
    await button(image).waitFor()
  }
  const selected=async name=>{
    const [request]=await Promise.all([page.waitForRequest(origin+icon),button(name).tap()])
    assert.equal(request.method(),'POST')
    assert.deepEqual(request.postDataJSON(),{path:path(name),largeIcon:false})
    assert.ok(request.headers().token===Token)
    await page.waitForFunction(()=>document.querySelector('.preview img')?.naturalWidth>0)
    const url=await page.locator('.preview img').getAttribute('src')
    assert.match(url,/^blob:/)
    return url
  }
  const receive=async name=>{
    const [post,get,file]=await Promise.all([page.waitForRequest(origin+prepare),
      page.waitForRequest(save),page.waitForEvent('download'),button('下载').tap()])
    assert.equal(post.method(),'POST')
    assert.deepEqual(post.postDataJSON(),{path:path(name)})
    assert.ok(post.headers().token===Token)
    assert.equal(get.method(),'GET')
    assert.equal(get.headers().token,undefined)
    assert.equal(file.url(),get.url())
    assert.equal(await file.failure(),null)
    assert.equal(page.url(),origin+'/user/files')
    return file
  }

  await open(origin)
  const smallUrl=await selected(image)
  const [enlarged]=await Promise.all([page.waitForRequest(origin+icon),button('放大预览').click()])
  assert.deepEqual(enlarged.postDataJSON(),{path:path(image),largeIcon:true})
  await page.waitForFunction(()=>document.querySelector('dialog img')?.naturalWidth>0)
  const bigUrl=await page.locator('dialog img').getAttribute('src')
  await button('关闭').click()
  await page.waitForFunction(url=>window.released.includes(url),bigUrl)
  const photo=await receive(image)
  assert.equal(photo.suggestedFilename(),image)
  const source=await readFile(path(image))
  assert.ok((await readFile(await photo.path())).equals(source))
  const range=await page.evaluate(async url=>{
    const reply=await fetch(url,{headers:{Range:'bytes=-377'}})
    return [reply.status,...new Uint8Array(await reply.arrayBuffer())]
  },photo.url())
  assert.deepEqual(range,[206,...source.subarray(-377)])
  await selected(empty)
  await page.waitForFunction(url=>window.released.includes(url),smallUrl)
  assert.equal((await readFile(await (await receive(empty)).path())).length,0)
  await button('清除全部').click()
  await page.getByLabel('选择 空目录').check()
  const directory=await receive('空目录')
  assert.equal(directory.suggestedFilename(),'空目录.7z')
  assert.equal((await readFile(await directory.path())).subarray(0,6).toString('hex'),'377abcaf271c')
  assert.ok(await page.evaluate(()=>document.documentElement.scrollWidth<=innerWidth))
  assert.ok(!requests.some(req=>req.url().includes('token=')||req.url().includes('username=')))
  assert.ok(!await page.evaluate(()=>document.cookie.includes('netdisk_file')))
  console.log('PASS browser file, PNG object URL lifecycle, Range, empty, directory .7z, mobile')

  // Keep the first preview and first preparation pending, then deliver each after cancellation.
  await page.evaluate(({icon,prepare})=>{
    const fetch=window.fetch
    window.fetch=(input,options)=>{
      if(input===icon&&!window.iconSignal){
        window.iconSignal=options.signal
        return new Promise(resolve=>{
          window.finishIcon=()=>resolve(new Response('late',{headers:{'Content-Type':'image/png'}}))
        })
      }
      if(input===prepare){
        window.prepareSignal=options.signal
        return new Promise(resolve=>{
          window.finishPrepare=()=>resolve(Response.json({downloadId:'a'.repeat(32),expiresIn:60,directory:false,rangeSupported:true}))
        })
      }
      return fetch(input,options)
    }
  },{icon,prepare})
  await button(empty).click()
  await page.waitForFunction(()=>window.iconSignal)
  const current=await selected(image)
  await button('下载').click()
  await button('取消准备').click()
  await page.evaluate(async()=>{
    window.finishIcon()
    window.finishPrepare()
    await new Promise(resolve=>requestAnimationFrame(resolve))
  })
  assert.ok(await page.evaluate(()=>window.iconSignal.aborted&&window.prepareSignal.aborted))
  assert.equal(await page.locator('.preview img').getAttribute('src'),current)
  assert.ok(!requests.some(req=>req.url().endsWith('a'.repeat(32))))
  await page.reload()
  await open(origin)
  await selected(image)
  await page.route(origin+prepare,r=>r.fulfill({status:429}))
  await button('下载').click()
  await page.getByText('等待下载的项目过多，请稍后重试').waitFor()
  assert.ok(!requests.some(req=>req.url().includes('/service/file/download?')))
  await page.unroute(origin+prepare)
  console.log('PASS stale preview, cancelled preparation and no GET downgrade')

  const discovery=origin+'/service/capabilities'
  for(const preview of [false,true]){
    await page.route(discovery,async route=>{
      const caps=await (await route.fetch()).json()
      await route.fulfill({json:{...caps,browserFileDownload:!preview,browserFilePreview:preview}})
    })
    await open(origin)
    if(preview){
      await selected(image)
      const [legacy]=await Promise.all([page.waitForEvent('download'),button('下载').tap()])
      assert.equal(new URL(legacy.url()).pathname,'/service/file/download')
      assert.ok((await readFile(await legacy.path())).equals(source))
    }else{
      await button(image).tap()
      await page.locator('.preview img[src^="/service/preview/fileIcon?"]').waitFor()
      assert.ok((await readFile(await (await receive(image)).path())).equals(source))
    }
    await page.unroute(discovery)
  }
  console.log('PASS independent download and preview capabilities')

  await open(interrupted)
  await button(large).click()
  const [broken]=await Promise.all([page.waitForEvent('download'),button('下载').click()])
  const failure=await broken.failure()
  const original=await readFile(path(large))
  if(!failure){
    assert.ok((await readFile(await broken.path())).equals(original))
    console.log('PASS Edge completed the interrupted download automatically')
  }else{
    console.log('Edge reported interruption:',failure)
    const suffix=await page.evaluate(async url=>{
      const reply=await fetch(url,{headers:{Range:'bytes=524288-'}})
      if(reply.status!==206)return [reply.status]
      const hash=await crypto.subtle.digest('SHA-256',await reply.arrayBuffer())
      return [206,...new Uint8Array(hash)]
    },broken.url())
    const hash=await crypto.subtle.digest('SHA-256',original.subarray(524288))
    assert.deepEqual(suffix,[206,...new Uint8Array(hash)])
    const [retry]=await Promise.all([page.waitForEvent('download'),button('下载').click()])
    assert.notEqual(retry.url(),broken.url())
    assert.ok((await readFile(await retry.path())).equals(original))
    console.log('PASS explicit browser Range and fresh download after interruption')
  }
  assert.deepEqual(errors,[])
}finally{await close()}
