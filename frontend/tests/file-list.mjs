import assert from 'node:assert/strict'
import {readFile,writeFile,unlink} from 'node:fs/promises'
import {join} from 'node:path'
import {openBrowser} from './edge.mjs'

// tests/browser_files.py supplies a private directory tree and native ls output.
const [origin,username,folder,small,expected]=process.argv.slice(2)
const password=process.env.NETDISK_TEST_PASSWORD
const {browser,close}=await openBrowser()
try{
  const ctx=await browser.newContext({ignoreHTTPSErrors:true,hasTouch:true})
  const {Token}=await (await ctx.request.post(origin+'/login',{data:{username,password}})).json()
  assert.ok(Token)
  await ctx.addInitScript(({username,Token})=>{
    localStorage.setItem('username',username)
    localStorage.setItem('Token',Token)
  },{username,Token})
  const page=await ctx.newPage()
  page.setDefaultTimeout(12000)
  const errors=[]
  let probes=0,legacy=0,infos=0
  page.on('pageerror',e=>errors.push(e.message))
  page.on('request',r=>{
    if(r.url().endsWith('/service/capabilities'))probes++
    if(r.url().endsWith('/service/file/listFiles'))legacy++
    if(r.url().endsWith('/service/file/info'))infos++
  })
  const button=name=>page.getByRole('button',{name,exact:true})
  const rows=page.locator('.fileline:not(.columns)')
  const start=async path=>{
    await page.getByLabel('目录路径').fill(path)
    await button('转到').click()
  }
  const enter=async path=>{
    await start(path)
    await page.locator('.crumb').filter({hasText:path}).waitFor()
    await page.locator('.filegrid[aria-busy=false]').waitFor()
  }
  const fit=async()=>assert.ok(await page.evaluate(()=>document.documentElement.scrollWidth<=innerWidth))
  const files=origin+'/user/files'
  await page.goto(files)
  await enter(folder)
  const reference=JSON.parse(await readFile(expected,'utf-8'))
  assert.equal(reference.length,10000)
  const names=new Intl.Collator('zh-CN',{numeric:true})
  reference.sort((a,b)=>names.compare(a.fileName,b.fileName))
  const archive=origin+'/service/file/download/archive/'
  const download=async(paths,method='zip')=>{
    const [request,save,file]=await Promise.all([
      page.waitForRequest(archive+'prepare'),
      page.waitForRequest(r=>r.url().startsWith(archive+'save?'),{timeout:60000}),
      page.waitForEvent('download',{timeout:60000}),
      button('下载压缩包').click()
    ])
    assert.equal(request.method(),'POST')
    assert.equal(request.headers().token,Token)
    const profile=method==='zip'?{method,codec:'deflate',level:9}:{method,codec:'',level:0}
    assert.deepEqual(request.postDataJSON(),{paths,...profile})
    assert.equal(save.method(),'POST')
    assert.ok(!save.postData())
    assert.match(save.url().slice(archive.length),/^save\?id=[0-9a-f]{32}$/)
    assert.equal(save.headers().token,undefined)
    assert.equal(file.url(),save.url())
    assert.equal(file.suggestedFilename(),'files.'+method)
    await file.saveAs(expected+'.'+paths.length+'.'+method)
    assert.equal(await file.failure(),null)
    assert.equal(page.url(),files)
    assert.equal(await page.evaluate(()=>document.cookie.includes('netdisk_archive_')),false)
  }
  const actual=[]
  for(let n=1;n<=100;n++){
    if(n>1){
      await page.getByLabel('页码').fill(String(n))
      await page.getByLabel('页码').press('Enter')
      await page.getByText('10000 个项目 · 第 '+n+' / 100 页',{exact:true}).waitFor()
    }
    const batch=await rows.evaluateAll(lines=>lines.map(el=>[
      el.querySelector('.name button').title,el.children[1].textContent]))
    assert.equal(batch.length,100)
    actual.push(...batch)
    await button('全选本页').click()
    if([1,10,100].includes(n))await download(reference.slice(0,n*100).map(e=>e.absolutePath))
  }
  assert.deepEqual(actual,reference.map(e=>[e.fileName,e.fileSize+' B']))
  assert.equal(infos,0)
  assert.equal(probes,1)
  await button('清除全部').click()
  await page.getByLabel('页码').fill('1')
  await page.getByLabel('页码').press('Enter')
  await page.getByLabel('选择 文档0.txt').check()
  await page.getByLabel('页码').fill('100')
  // An unrelated re-render must preserve the unsubmitted page number.
  await page.getByLabel('选择 文档0.txt').evaluate(input=>input.dispatchEvent(new Event('change')))
  await page.getByLabel('选择 文档0.txt').evaluate(input=>input.dispatchEvent(new Event('change')))
  assert.equal(await page.getByLabel('页码').inputValue(),'100')
  await page.getByLabel('页码').press('Enter')
  await page.getByLabel('选择 文档9999.txt').check()
  await download([reference[0].absolutePath,reference.at(-1).absolutePath])
  await button('全选本页').click()
  await page.getByRole('link',{name:'已选 101 项'}).waitFor()
  await button('取消本页选择').click()
  await page.getByRole('link',{name:'已选 1 项'}).waitFor()
  await page.setViewportSize({width:390,height:844})
  await fit()
  await button('上一页').first().tap()
  assert.equal(await page.getByLabel('页码').inputValue(),'99')
  await page.getByText('列表设置').click()
  await page.getByLabel('降序').check()
  await page.getByText('10000 个项目 · 第 1 / 100 页',{exact:true}).waitFor()
  assert.equal(await rows.first().locator('button').innerText(),'文档9999.txt')
  await page.getByLabel('降序').uncheck()
  await page.getByText('列表设置').click()
  assert.ok(await page.getByLabel('选择 文档0.txt').isChecked())
  await button('清除全部').tap()
  console.log('PASS 10,000 native entries, 100 pages, global ordering, selection and touch')

  await enter(small)
  await page.getByLabel('选择 空目录').check()
  await download([join(small,'空目录').replaceAll('\\','/')])
  await page.getByLabel('选择 普通文件.txt').check()
  await page.getByText('列表设置').click()
  await page.getByLabel('压缩格式').selectOption({label:'TAR'})
  await page.getByText('列表设置').click()
  await download(['空目录','普通文件.txt'].map(name=>join(small,name).replaceAll('\\','/')),'tar')
  await button('清除全部').click()
  await button('普通文件.txt').tap()
  assert.equal(infos,0)
  const file=join(small,'普通文件.txt')
  await writeFile(file,'1234567')
  await button('刷新属性').tap()
  await page.getByText('属性已更新').waitFor()
  await page.locator('.selection').getByText(/普通文件 · 大小 7 B/).waitFor()
  assert.equal(await rows.filter({hasText:'普通文件.txt'}).locator(':scope > span').innerText(),'7 B')
  assert.equal(infos,1)
  await fit()
  await page.evaluate(()=>{navigator.clipboard.writeText=async paths=>{window.copied=paths}})
  await button('复制路径').tap()
  assert.equal(await page.evaluate(()=>window.copied),file.replaceAll('\\','/'))
  // Change the selection on disk between preflight and the browser's form POST.
  const saveRoute=/\/service\/file\/download\/archive\/save\?id=/
  await page.route(saveRoute,async route=>{
    await unlink(file)
    await route.continue()
  },{times:1})
  await button('下载压缩包').click()
  await page.getByText('所选项目已不可用，请刷新目录后重试').waitFor()
  assert.equal(page.url(),files)
  await button('下载压缩包').click()
  await page.getByRole('alert').filter({hasText:'所选项目已不存在'}).waitFor()
  await button('刷新属性').click()
  await page.getByRole('alert').filter({hasText:'已不存在'}).waitFor()
  assert.equal(await page.locator('.selection a').count(),0)
  await button('刷新目录').click()
  await button('普通文件.txt').waitFor({state:'detached'})
  await button('空目录').click()
  await page.getByText('目录为空',{exact:true}).waitFor()
  await button('上一级').click()
  await button('另一个.txt').waitFor()
  await button('千项').tap()
  await page.getByText('1000 个项目 · 第 1 / 10 页',{exact:true}).waitFor()
  assert.equal(await rows.count(),100)
  await page.getByLabel('页码').fill('10')
  await page.getByLabel('页码').press('Enter')
  assert.equal(await rows.last().locator('button').innerText(),'条目999')
  await button('上一级').click()
  await button('另一个.txt').waitFor()
  console.log('PASS explicit stat, changed size, copy, deleted file, empty directory, parent')

  // Control the browser's stream boundaries, including a valid end record without EOF.
  await page.evaluate(()=>{
    const fetch=window.fetch
    window.aborted=0
    window.fetch=async(input,options)=>{
      if(input!=='/service/file/list'||!JSON.parse(options.body).path.startsWith('mock/'))
        return fetch(input,options)
      const body=new ReadableStream({
        start(controller){
          window.stream=controller
          options.signal.addEventListener('abort',()=>{
            window.aborted++
            controller.error(options.signal.reason)
          },{once:true})
        }
      })
      return new Response(body,{headers:{'Content-Type':'application/x-ndjson'}})
    }
  })
  const push=async(text,close=false)=>page.evaluate(({text,close})=>{
    const data=new TextEncoder().encode(text)
    if(text==='[bad UTF-8]')window.stream.enqueue(Uint8Array.of(255,10))
    else if(data.length<500){
      for(const byte of data)window.stream.enqueue(Uint8Array.of(byte))
    }else window.stream.enqueue(data)
    if(close)window.stream.close()
  },{text,close})
  const row={fileName:'测试🗂.txt',absolutePath:'/测试🗂.txt',isDirectory:false,
    lastModifiedMs:'-1',fileSize:'18446744073709551615'}
  const line=x=>JSON.stringify(x)+'\n'
  const end=line({end:true,count:'1'})
  const begin=async(name='mock/list')=>{
    await page.evaluate(()=>{window.stream=null})
    await start(name)
    await page.waitForFunction(()=>window.stream!==null)
  }
  await button('另一个.txt').click()
  await begin()
  await push(line(row)+end)
  await button(row.fileName).waitFor()
  assert.ok(await button(row.fileName).isDisabled())
  assert.ok(await button('上传文件').isDisabled())
  assert.equal(await page.locator('.selection').count(),0)
  await button('取消读取').click()
  await page.getByText(/已取消读取/).waitFor()
  assert.equal(await page.evaluate(()=>window.aborted),1)
  assert.ok(await page.getByLabel('选择 另一个.txt').isChecked())
  await begin()
  await push(line(row))
  await button(row.fileName).waitFor()
  await start('mock/new')
  await page.waitForFunction(()=>window.aborted===2)
  await push(line(row)+end,true)
  await page.locator('.crumb').filter({hasText:'mock/new'}).waitFor()
  await button(row.fileName).click()
  await page.getByText(/18,446,744,073,709,551,615 字节/).waitFor()
  const invalid=['',line(row),line(row)+end.trim(),end,line(row)+end+end,line(row)+end+line(row),
    'not json\n',line({...row,fileSize:'18446744073709551616'})+end,
    line({...row,lastModifiedMs:'-9223372036854775809'})+end,
    line({...row,isDirectory:0})+end,line(row)+line(row)+line({end:true,count:'2'}),
    '[bad UTF-8]','x'.repeat(256*1024)]
  for(const text of invalid){
    await begin()
    await push(text,true)
    await page.locator('.notice[role=alert]').waitFor()
    assert.equal(await page.getByText('目录为空').count(),0)
    assert.ok(await page.getByLabel('选择 '+row.fileName).isChecked())
  }
  await begin()
  await push(line(row)+end)
  await button(row.fileName).waitFor()
  await page.evaluate(()=>window.stream.error(new TypeError('interrupted')))
  await page.locator('.notice[role=alert]').waitFor()
  await page.evaluate(()=>{window.stream=null})
  await button('重试').click()
  await page.waitForFunction(()=>window.stream!==null)
  const almost={...row,fileName:'比较.zip',absolutePath:'/比较.zip',fileSize:'18446744073709551614',lastModifiedMs:'1'}
  await push(line(row)+line(almost)+line({end:true,count:'2'}),true)
  await page.locator('.crumb').filter({hasText:'mock/list'}).waitFor()
  await page.getByText('列表设置').click()
  for(const [sort,first] of [['bySize',almost],['byDate',row],['byExt',row]]){
    await page.getByLabel('排序方式').selectOption(sort)
    assert.equal(await rows.first().locator('button').innerText(),first.fileName)
  }
  await page.getByText('列表设置').click()
  assert.equal(legacy,0)
  console.log('PASS split UTF-8, pending EOF, cancellation, replacement, invalid streams, retry and uint64')

  // Simulate a peer that still returns data after the caller has aborted.
  await page.evaluate(row=>{
    const fetch=window.fetch
    window.fetch=(input,options)=>{
      if(input!=='/service/file/info')return fetch(input,options)
      window.statSignal=options.signal
      return new Promise(resolve=>{
        window.finishStat=()=>resolve(Response.json({...row,isRegularFile:true}))
      })
    }
  },row)
  await button(row.fileName).click()
  await button('刷新属性').click()
  await button('正在读取属性…').waitFor()
  await button(almost.fileName).click()
  assert.ok(await page.evaluate(()=>window.statSignal.aborted))
  await page.evaluate(async()=>{
    window.finishStat()
    await new Promise(resolve=>requestAnimationFrame(resolve))
  })
  assert.equal(await page.locator('.selection h2').innerText(),almost.fileName)
  assert.equal(await page.getByText('属性已更新').count(),0)

  // Ignore a late preparation even if the server has already issued a ticket.
  await page.evaluate(()=>{
    const fetch=window.fetch
    window.fetch=(input,options)=>{
      if(input!=='/service/file/download/archive/prepare')return fetch(input,options)
      window.ticketSignal=options.signal
      return new Promise(resolve=>{
        window.finishTicket=()=>resolve(Response.json({downloadId:'a'.repeat(32),expiresIn:60}))
      })
    }
  })
  for(const action of ['取消准备',row.fileName]){
    await button('下载压缩包').click()
    await button('取消准备').waitFor()
    await button(action).click()
    assert.ok(await page.evaluate(()=>window.ticketSignal.aborted))
    await page.evaluate(async()=>{
      window.finishTicket()
      await new Promise(resolve=>requestAnimationFrame(resolve))
    })
    assert.equal(await page.locator('iframe[name="archive-'+'a'.repeat(32)+'"]').count(),0)
  }
  await begin()
  const huge=Array.from({length:10},(_,i)=>({...row,fileName:String(i),absolutePath:'/'+i+'文'.repeat(40000)}))
  await push(huge.map(line).join('')+line({end:true,count:'10'}),true)
  await page.getByText('10 个项目',{exact:true}).waitFor()
  await button('全选本页').click()
  await button('下载压缩包').click()
  await page.getByText(/所选路径过长/).waitFor()
  console.log('PASS native attachment, stale and cancelled preparation, UTF-8 manifest limit')

  const caps='**/service/capabilities'
  const old='**/service/file/listFiles'
  const profile={method:'zip',codec:'deflate',minLevel:0,maxLevel:9,defaultLevel:6}
  const base={version:1,download:[profile],batchDownloadArchive:true}
  await page.route(caps,r=>r.fulfill({status:503}))
  await page.goto(files)
  await page.locator('.notice[role=alert]').waitFor()
  assert.equal(legacy,0)
  assert.equal(await page.getByText('目录为空').count(),0)
  await page.unroute(caps)
  await page.route(caps,r=>r.fulfill({json:{...base,listFiles:true,resumableUpload:{checkpointBytes:0}}}))
  await button('重试').click()
  await page.getByText(/未能确认上传能力/).waitFor()
  await enter(small)
  assert.ok(await button('上传文件').isDisabled())
  assert.equal(legacy,0)
  await page.unroute(caps)
  for(const java of [true,false]){
    const item={fileName:'另一个.txt',absolutePath:join(small,'另一个.txt').replaceAll('\\','/'),isDirectory:false,fileSize:42,
      ...(java?{lastModified:'2025-01-02T03:04:05.000+00:00'}:{lastModified:0,fileSizeAvailable:false})}
    await page.route(caps,r=>r.fulfill(java?{status:404}:{json:base}))
    const dir={...item,fileName:'空目录',isDirectory:true,absolutePath:join(small,'空目录').replaceAll('\\','/')}
    await page.route(old,r=>r.fulfill({json:[item,dir]}))
    await page.goto(files)
    await button(item.fileName).click()
    await rows.getByText(java?'42 B':'无法获取',{exact:true}).waitFor()
    await page.locator('.preview img[src^="/service/preview/fileIcon?"]').waitFor()
    const [plain]=await Promise.all([page.waitForEvent('download'),button('下载').click()])
    assert.equal(new URL(plain.url()).pathname,'/service/file/download')
    assert.equal(await plain.failure(),null)
    assert.equal(await button('刷新属性').count(),0)
    const [zip]=await Promise.all([page.waitForEvent('download'),button('下载压缩包').click()])
    const {pathname,searchParams:params}=new URL(zip.url())
    assert.equal(pathname,'/service/file/batchDownload/zip')
    assert.deepEqual(JSON.parse(decodeURIComponent(atob(params.get('path')))),[item.absolutePath])
    assert.equal(await zip.failure(),null)
    await button('清除全部').click()
    await page.getByLabel('选择 空目录').check()
    await page.getByText(/旧版批量下载链接含登录信息/).waitFor()
    const [oldLinks]=await Promise.all([page.waitForEvent('download'),button('获取批量下载链接').click()])
    assert.equal(new URL(oldLinks.url()).pathname,'/service/file/batchDownload')
    assert.equal(await oldLinks.failure(),null)
    const [folderZip]=await Promise.all([page.waitForEvent('download'),button('下载压缩包').click()])
    const link=new URL(folderZip.url())
    assert.equal(link.pathname,'/service/file/download')
    assert.equal(link.searchParams.get('useZip'),'true')
    assert.equal(decodeURIComponent(atob(link.searchParams.get('path'))),dir.absolutePath)
    assert.equal(await folderZip.failure(),null)
    await page.unroute(old)
    await page.route(old,r=>r.fulfill({json:[{...item,absolutePath:'D:/'+'长'.repeat(1500)}]}))
    await enter('legacy-too-long')
    await button(item.fileName).click()
    await button('下载压缩包').click()
    await page.getByText('旧版服务器的下载地址过长，请分批下载').waitFor()
    await page.unroute(caps)
    await page.unroute(old)
  }
  assert.equal(legacy,4)
  assert.deepEqual(errors,[])
  console.log('PASS delayed stat, discovery retry, isolated upload error, Java and legacy C++ fixtures')
}catch(e){
  console.error(e)
  throw e
}finally{await close()}
