import assert from 'node:assert/strict'
import {mkdtemp,mkdir,readFile,writeFile,rm} from 'node:fs/promises'
import {tmpdir} from 'node:os'
import {join} from 'node:path'
import {openBrowser} from './edge.mjs'

const [origin,username,screens]=process.argv.slice(2)
const password=process.env.NETDISK_TEST_PASSWORD
const root=await mkdtemp(join(tmpdir(),'netdisk-web-'))
const sample=join(root,'项目说明.txt')
const text='文件管理与传输测试'
await writeFile(sample,text)
await mkdir(join(root,'归档目录'))
await writeFile(join(root,'空文件.txt'),'')
const {browser,close}=await openBrowser()
try{
  const ctx=await browser.newContext({ignoreHTTPSErrors:true})
  const res=await ctx.request.post(origin+'/login',{data:{username,password}})
  const {Token}=await res.json()
  assert.ok(Token)
  await ctx.addInitScript(({username,Token})=>{
    localStorage.setItem('username',username);localStorage.setItem('Token',Token)
  },{username,Token})
  const page=await ctx.newPage()
  const errors=[]
  page.on('pageerror',e=>errors.push(e.message))
  async function directory(target){
    await page.getByLabel('目录路径').fill(target)
    await page.getByRole('button',{name:'转到',exact:true}).click()
    await page.locator('.crumb').filter({hasText:target}).waitFor()
  }
  for(const [device,width,height,touch] of [['desktop',1440,900,false],['tablet',820,1180,true],['mobile',390,844,true],['surface',1366,912,true]]){
    const layout=await browser.newContext({viewport:{width,height},hasTouch:touch,ignoreHTTPSErrors:true,storageState:await ctx.storageState()})
    const p=await layout.newPage()
    await p.goto(origin)
    await p.evaluate(({username,Token})=>{localStorage.setItem('username',username);localStorage.setItem('Token',Token)},{username,Token})
    for(const [id,title] of [['files','文件管理'],['downloadAndExtract','下载并解压'],['batchUploadFiles','批量上传']]){
      await p.goto(origin+'/user/'+id)
      await p.getByRole('heading',{name:title,exact:true}).waitFor()
      if(id==='files')await p.locator('.name button').first().waitFor()
      if(id==='batchUploadFiles')await p.getByLabel('主机地址').focus()
      assert.ok(await p.evaluate(()=>document.documentElement.scrollWidth<=innerWidth),device+id)
      if(screens)await p.screenshot({path:join(screens,device+'-'+id+'.png')})
    }
    await layout.close()
  }
  await page.goto(origin+'/user/files')
  if(process.platform==='win32'){
    const volumes=await page.locator('.fileline .name button').allTextContents()
    const drive=volumes.find(v=>/^D:[\\/]?$/i.test(v))
    if(drive){
      await page.getByRole('button',{name:drive,exact:true}).click()
      await page.locator('.crumb').waitFor()
      const paging=page.locator('.fileline').filter({has:page.getByRole('button',{name:'pagefile.sys',exact:true})})
      if(await paging.count())assert.doesNotMatch(await paging.innerText(),/无法获取/)
    }
  }
  await directory(root)
  await page.getByText('0 B',{exact:true}).waitFor()
  await page.getByRole('button',{name:'项目说明.txt'}).click()
  const [download]=await Promise.all([page.waitForEvent('download'),
    page.getByRole('button',{name:'下载',exact:true}).click()])
  assert.match(download.url(),/\/download\/save\/[0-9a-f]{32}$/)
  assert.equal(await readFile(await download.path(),'utf8'),text)
  await page.getByLabel('选择 空文件.txt').check()
  const [archiveFile]=await Promise.all([page.waitForEvent('download'),page.getByText('下载压缩包').click()])
  assert.match(archiveFile.url(),/\/archive\/save\?id=[0-9a-f]{32}$/)
  assert.equal(await archiveFile.failure(),null)
  await page.locator('input[type=file]').setInputFiles({name:'网页上传.txt',mimeType:'text/plain',buffer:Buffer.from(text)})
  await page.getByText(/上传完成：成功 1/).waitFor()
  assert.equal(await readFile(join(root,'网页上传.txt'),'utf8'),text)
  await page.route('**/service/file/listFiles',r=>r.fulfill({json:[{fileName:'旧版文件',absolutePath:'/old',isDirectory:false,fileSize:42,lastModified:0}]}))
  await page.route('**/service/capabilities',route=>route.fulfill({status:404,body:''}))
  await page.goto(origin+'/user/files')
  await directory('/old')
  await page.getByText('42 B',{exact:true}).waitFor()
  await page.unroute('**/service/file/listFiles')
  await page.goto(origin+'/user/files')
  await page.getByText('列表设置').click()
  assert.equal(await page.getByLabel('压缩格式').locator('option').count(),6)
  await page.unroute('**/service/capabilities')
  for(const upload of [false,true]){
    await page.goto(origin+'/user/'+(upload?'batchUploadFiles':'downloadAndExtract'))
    const dest=join(root,upload?'send':'pull')
    if(upload){
      await page.getByLabel('主机地址').fill(new URL(origin).host)
      await page.getByLabel('用户名').fill(username)
      await page.getByLabel('密码').fill(password)
      await page.getByLabel('上传路径').fill(sample)
      await page.getByText('传输设置').click()
      await page.getByRole('button',{name:'检测双方支持的压缩格式'}).click()
      await page.getByText('已加载双方支持的压缩格式').waitFor()
    }else{
      // The server-side extractor still accepts legacy direct links, independently of the browser grant.
      const archive=new URL('/service/file/download',origin)
      archive.searchParams.set('username',username)
      archive.searchParams.set('token',Token)
      archive.searchParams.set('path',btoa(encodeURIComponent(sample.replaceAll('\\','/'))))
      archive.searchParams.set('useZip','true');archive.searchParams.set('compressMethod','zip')
      await page.getByLabel('下载链接').fill(archive.href)
    }
    await page.getByLabel('保存路径').fill(dest)
    await page.getByRole('button',{name:upload?'开始上传':'开始下载'}).click()
    await page.getByText('已完成',{exact:true}).waitFor()
    assert.equal(await readFile(join(dest,'项目说明.txt'),'utf8'),text)
  }
  // Exercise the legacy synchronous path with an older capability document.
  await page.route('**/service/capabilities',async route=>{
    const response=await route.fetch()
    const data=await response.json()
    delete data.transferTasks
    delete data.backgroundBatchUpload
    delete data.backgroundExtraction
    await route.fulfill({response,json:data})
  })
  // Keep the HTTP request open while the browser loses its progress connection.
  await page.route('**/user/sockjs.js',route=>route.fulfill({contentType:'application/javascript',body:
    'window.channels=[];window.resumes=[];window.SockJS=class {constructor(){channels.push(this);setTimeout(()=>{this.onopen?.();this.onmessage?.({data:JSON.stringify({currentId:channels.length})})},10)}send(data){resumes.push(JSON.parse(data).id)}close(){this.onclose?.()}}'}))
  for(const upload of [false,true]){
    const id=upload?'batchUploadFiles':'downloadAndExtract'
    let posts=0, release
    const held=new Promise(resolve=>{release=resolve})
    await page.route('**/service/util/'+id,async route=>{posts++;await held;await route.fulfill({json:{status:'stop succeed'}})})
    await page.route('**/service/util/stopTransfer',async route=>{
      assert.equal(route.request().postDataJSON().sessionID,1)
      await route.fulfill({json:{status:'succeed'}});release()
    })
    await page.goto(origin+'/user/'+id)
    if(upload){
      await page.getByLabel('主机地址').fill(new URL(origin).host);await page.getByLabel('用户名').fill(username)
      await page.getByLabel('密码').fill(password);await page.getByLabel('上传路径').fill(sample)
    }else await page.getByLabel('下载链接').fill(sample)
    await page.getByLabel('保存路径').fill(root)
    await page.getByRole('button',{name:upload?'开始上传':'开始下载'}).click()
    await page.getByText('传输中',{exact:true}).waitFor()
    await page.evaluate(()=>window.channels[0].close())
    await page.waitForFunction(()=>window.resumes.length===1)
    assert.deepEqual(await page.evaluate(()=>window.resumes),[1])
    await page.getByRole('button',{name:'停止传输'}).click()
    await page.getByText('已停止',{exact:true}).waitFor()
    assert.equal(posts,1)
    await page.unroute('**/service/util/'+id)
    await page.unroute('**/service/util/stopTransfer')
  }
  await page.unroute('**/service/capabilities')
  await page.goto(origin+'/user/batchUploadFiles')
  await page.getByText('传输设置').click()
  await page.getByLabel('服务器间传输协议').selectOption('http')
  await page.getByLabel('使用代理').check()
  assert.equal(await page.getByLabel('代理协议').inputValue(),'http')
  await page.getByLabel('代理协议').selectOption('socks5')
  await page.getByLabel('代理主机').fill('127.0.0.1')
  await page.getByLabel('端口',{exact:true}).fill('1080')
  await page.getByLabel('代理用户名（可选）').fill('proxy-user')
  await page.getByLabel('代理密码').fill('proxy-secret')
  await page.getByLabel('主机地址').fill('peer.invalid:443')
  await page.getByLabel('用户名',{exact:true}).fill(username)
  await page.getByLabel('密码',{exact:true}).fill(password)
  let proxiedProbes=0
  await page.route('**/service/util/loginUploadPeer',async route=>{
    const body=route.request().postDataJSON()
    assert.equal(body.proxyType,'socks5')
    assert.equal(body.proxyUsername,'proxy-user')
    assert.equal(body.proxyPassword,'proxy-secret')
    assert.equal(body.host,'peer.invalid')
    assert.equal(body.queryCapabilities,true)
    proxiedProbes++
    await route.fulfill({json:{loginStatus:'success',Token:'test-token'}})
  })
  await page.getByRole('button',{name:'检测双方支持的压缩格式'}).click()
  await page.getByRole('status').waitFor()
  assert.equal(proxiedProbes,1)
  assert.doesNotMatch(await page.evaluate(()=>JSON.stringify(localStorage)),/proxy-user|proxy-secret/)
  await page.route('**/service/capabilities',route=>route.fulfill({status:404,body:''}))
  const [legacyResponse]=await Promise.all([
    page.waitForResponse(response=>new URL(response.url()).pathname==='/service/capabilities'),
    page.goto(origin+'/user/downloadAndExtract')
  ])
  assert.equal(legacyResponse.status(),404)
  await page.getByText('传输设置').click()
  const socksOption=page.getByLabel('代理协议').locator('option[value=socks5]')
  assert.equal(await socksOption.evaluate(option=>option.disabled),true)
  assert.deepEqual(errors,[])
  console.log('PASS: responsive layouts, legacy size, file upload/download, two real transfers, resume and stop')
}finally{await close();await rm(root,{recursive:true,force:true})}
