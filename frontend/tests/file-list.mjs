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
  await page.getByLabel('选择 文档0.txt').check()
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
  }
  assert.deepEqual(actual,reference.map(e=>[e.fileName,e.fileSize+' B']))
  assert.equal(infos,0)
  assert.equal(probes,1)
  await page.getByLabel('选择 文档9999.txt').check()
  const zip=await page.getByText('下载压缩包').getAttribute('href')
  const paths=JSON.parse(decodeURIComponent(atob(new URL(zip,origin).searchParams.get('path'))))
  assert.deepEqual(paths,[reference[0].absolutePath,reference.at(-1).absolutePath])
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
  await unlink(file)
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

  const caps='**/service/capabilities'
  const old='**/service/file/listFiles'
  const profile={method:'tar',codec:'tar',minLevel:0,maxLevel:0,defaultLevel:0}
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
    const item={fileName:'旧版文件.txt',absolutePath:'D:/旧版文件.txt',isDirectory:false,fileSize:42,
      ...(java?{lastModified:'2025-01-02T03:04:05.000+00:00'}:{lastModified:0,fileSizeAvailable:false})}
    await page.route(caps,r=>r.fulfill(java?{status:404}:{json:base}))
    await page.route(old,r=>r.fulfill({json:[item]}))
    await page.goto(files)
    await button(item.fileName).click()
    await rows.getByText(java?'42 B':'无法获取',{exact:true}).waitFor()
    assert.equal(await button('刷新属性').count(),0)
    await page.unroute(caps)
    await page.unroute(old)
  }
  assert.equal(legacy,2)
  assert.deepEqual(errors,[])
  console.log('PASS delayed stat, discovery retry, isolated upload error, Java and legacy C++ fixtures')
}catch(e){
  console.error(e)
  throw e
}finally{await close()}
