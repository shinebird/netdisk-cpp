import assert from 'node:assert/strict'
import {mkdir,readFile,writeFile} from 'node:fs/promises'
import {basename,join} from 'node:path'
import {openBrowser} from './edge.mjs'

const [origin,host,base,first,second,empty,root,mode]=process.argv.slice(2)
const {browser,close}=await openBrowser()
try{
  const page=await browser.newPage({ignoreHTTPSErrors:true,hasTouch:true,viewport:{width:390,height:844}})
  page.setDefaultTimeout(18000)
  const errors=[]
  page.on('pageerror',e=>errors.push(e.name))
  await page.goto(origin+'/user/login')
  await page.getByLabel('用户名').fill('user')
  await page.getByLabel('密码').fill(process.env.NETDISK_TEST_PASSWORD)
  await Promise.all([page.waitForURL('**/user/files'),page.getByRole('button',{name:'登录'}).click()])
  const checking=mode==='preflight'
  const requests=[]
  if(checking)page.on('request',r=>{
    if(/\/service\/(transfer\/(upload|extract)|file\/download\/archive\/prepare)$/.test(r.url()))requests.push(r.url())
  })
  if(mode==='links'||checking){
    await page.getByLabel('目录路径').fill(base)
    await page.getByRole('button',{name:'转到',exact:true}).click()
    await page.locator('.crumb').filter({hasText:base}).waitFor()
    await page.getByText('列表设置').tap()
    await page.getByLabel('显示复选框').check()
    const preserve=page.getByLabel('打包下载时保留文件软链接和硬链接')
    assert(!await preserve.isChecked())
    await preserve.check()
    await page.getByLabel('压缩格式').selectOption({label:'TAR'})
    await page.getByText('列表设置').tap()
    await page.getByLabel('选择 '+basename(first),{exact:true}).check()
    if(checking){
      const inspect=page.getByRole('button',{name:'归档预检'})
      // Delay just the response to open. Cancelling must release its reservation, never start a scan.
      const controls='**/service/file/archive/preflight/'
      let release,ready,opened,sources=0
      const gate=new Promise(resolve=>{release=resolve})
      const waiting=new Promise(resolve=>{ready=resolve})
      page.on('request',r=>{if(r.url().endsWith('/archive/preflight/source'))sources++})
      await page.route(controls+'open',async route=>{
        const response=await route.fetch()
        opened=(await response.json()).preflightId
        ready()
        await gate
        await route.fulfill({response})
      },{times:1})
      await inspect.tap()
      await waiting
      await page.getByRole('button',{name:'取消预检'}).tap()
      await page.getByText('正在取消预检…').waitFor()
      const cancelled=page.waitForResponse(controls+'cancel')
      release()
      assert.equal((await (await cancelled).json()).preflightId,opened)
      await page.getByText('预检已取消。').waitFor()
      assert.equal(sources,0)
      // Lose WSS and hold the source request until the fallback has observed this same ID.
      await page.route('**/service/websocket/ticket',r=>r.fulfill({status:503,body:''}))
      let resume,sourceId
      const pending=new Promise(resolve=>{resume=resolve})
      const polled=page.waitForResponse(controls+'status')
      await page.route(controls+'source',async route=>{
        const id=sourceId=route.request().headers()['netdisk-preflight-id']
        assert(id&&id!==opened)
        await pending
        await route.continue()
      })
      await inspect.tap()
      try{
        const observed=await (await polled).json()
        assert.equal(observed.state,'RESERVED')
        assert.notEqual(observed.preflightId,opened)
      }finally{resume()}
      await page.getByText(/预检通过/).waitFor()
      assert.equal(sources,1)
      await page.unroute(controls+'source')
      await page.unroute('**/service/websocket/ticket')
      assert.equal(sourceId,(await polled).request().postDataJSON().preflightId)
      await page.getByText(/硬链接 1 · 软链接 2/).waitFor()
      await page.getByLabel('选择 '+basename(first),{exact:true}).uncheck()
      await page.getByText(/预检通过/).waitFor({state:'hidden'})
    }else{
      const [prepared,file]=await Promise.all([
        page.waitForResponse('**/service/file/download/archive/prepare'),
        page.waitForEvent('download'),
        page.getByRole('button',{name:'下载压缩包',exact:true}).tap()
      ])
      assert.equal(prepared.status(),200)
      assert.equal(prepared.request().postDataJSON().preserveLinks,true)
      await file.saveAs(join(root,'browser.tar'))
      console.log('PASS browser linked archive ticket and download')
    }
  }
  for(const push of [true,false]){
    const op=push?'upload':'extract'
    await page.goto(origin+'/user/'+(push?'batchUploadFiles':'downloadAndExtract'))
    const tree=page.getByLabel('保留目录结构')
    if(!push){
      await page.getByLabel('来源类型').selectOption({label:'远端网盘'})
    }
    await page.getByLabel('主机地址').fill(host)
    await page.getByLabel('用户名',{exact:true}).fill('user')
    await page.getByLabel('密码',{exact:true}).fill(process.env.NETDISK_PEER_PASSWORD)
    await page.getByLabel('保存路径').fill(join(root,'web-'+op))
    await tree.check()
    await page.getByLabel(push?'源服务器基目录':'远端网盘基目录').fill(base)
    const input=page.getByLabel(push?'源文件及目录':'远端文件及目录')
    const links=mode==='links'||checking
    const delta=mode==='delta'
    const resumeArchive=mode==='resume'
    const incremental=mode==='incremental'||delta||resumeArchive
    const comparing=mode==='compare'||incremental
    const skipping=mode==='skip'||comparing
    const paths=links||skipping?[first]:[first,second,empty]
    await input.fill(paths.join('\n'))
    const start=page.getByRole('button',{name:push?'开始上传':'开始下载'})
    if(push&&!links&&!skipping){
      const mode=page.getByLabel('服务器间传输协议')
      for(const protocol of ['http','java']){
        await mode.selectOption(protocol)
        assert(await start.isDisabled())
      }
      await mode.selectOption('verified')
      await tree.uncheck()
      assert.equal(await page.getByLabel('上传路径').inputValue(),'')
      await tree.check()
      assert.equal(await input.inputValue(),paths.join('\n'))
    }
    if(links){
      await page.getByText('传输设置',{exact:true}).tap()
      await page.getByLabel('保留文件软链接和硬链接').check()
      if(push){
        const protocol=page.getByLabel('服务器间传输协议')
        await protocol.selectOption('java')
        assert(await start.isDisabled())
        await protocol.selectOption('verified')
        assert(await page.getByLabel('保留文件软链接和硬链接').isChecked())
      }
      assert(await page.getByLabel('跳过已有的同名普通文件').isDisabled())
      await page.getByLabel('接收端无法创建链接时允许复制文件').check()
      assert.equal(await page.getByLabel('压缩格式').locator('option:checked').innerText(),'ZSTD')
    }else if(comparing){
      if(incremental){
        const settings=page.getByText('传输设置',{exact:true})
        await settings.tap()
        await page.getByLabel('压缩格式').selectOption({label:'TAR'})
        await settings.tap()
      }
      const target=join(root,'web-'+op,basename(first))
      await mkdir(target,{recursive:true})
      await writeFile(join(target,'0'),'')
      await writeFile(join(target,'1'),'keep')
      await page.getByLabel('内容相同则跳过，不同则停止').check()
      await page.getByRole('button',{name:'归档预检'}).tap()
      await page.locator('strong').filter({hasText:'同名文件大小不同'}).first().waitFor()
      await page.getByLabel('内容相同则跳过，不同则覆盖').check()
      await page.getByRole('button',{name:'归档预检'}).tap()
      await page.getByText(/至少覆盖 1 个文件/).waitFor()
      await writeFile(join(target,'2'),await readFile(join(first,'2')))
      await page.getByLabel('预检时比较文件内容',{exact:false}).check()
      await page.getByRole('button',{name:'归档预检'}).tap()
      await page.getByText(/SHA-256 内容比较已完成/).waitFor()
      await page.getByText(/源端读取 2 字节 · 目标端读取 2 字节/).waitFor()
      if(delta)await writeFile(join(target,'1'),(await readFile(join(first,'1'))).subarray(1))
      if(incremental)await page.getByLabel(delta?'块级增量传输':'文件级增量传输',{exact:false}).check()
      if(resumeArchive){
        const option=page.getByLabel('保留完整文件检查点')
        assert(!await option.isChecked())
        await option.check()
        assert.equal(await page.getByLabel('上次任务 ID').inputValue(),'')
      }
      if(incremental){
        await page.getByRole('button',{name:'归档预检'}).tap()
        await page.getByText(/预计传输正文/).waitFor()
      }
      const started=[]
      page.on('request',r=>{if(r.url().endsWith('/service/transfer/'+op))started.push(r)})
      page.once('dialog',d=>d.dismiss())
      await start.tap()
      assert.equal(started.length,0)
      if(delta)assert.deepEqual(await readFile(join(target,'1')),(await readFile(join(first,'1'))).subarray(1))
      else assert.equal(await readFile(join(target,'1'),'utf8'),'keep')
      page.once('dialog',async d=>{
        assert.match(d.message(),/仅在内容不同时覆盖/)
        await d.accept()
      })
    }else if(skipping){
      const target=join(root,'web-'+op,basename(first))
      await mkdir(target,{recursive:true})
      await writeFile(join(target,'1'),'keep')
      await page.getByLabel('跳过已有的同名普通文件').check()
      await page.getByRole('button',{name:'归档预检'}).tap()
      await page.getByText(/目标端预计跳过 1 个文件/).waitFor()
      await page.getByText(/预计写入 44 字节/).waitFor()
      assert.equal(await readFile(join(target,'1'),'utf8'),'keep')
    }else await page.getByText('甲/同名;1.txt',{exact:true}).waitFor()
    if(checking){
      await page.getByRole('button',{name:'归档预检'}).tap()
      await page.getByText(/预检有提醒/).waitFor()
      await page.getByText(/硬链接 1 · 软链接 2/).waitFor()
      assert(await page.evaluate(()=>document.documentElement.scrollWidth<=innerWidth))
      const target=join(root,'web-'+op)
      await mkdir(target)
      await writeFile(join(target,basename(first)),'keep',{flag:'wx'})
      const retry=page.getByRole('button',{name:'重新预检'})
      const download=async()=>{
        const [file]=await Promise.all([page.waitForEvent('download'),page.getByRole('button',{name:'导出 JSON 报告'}).tap()])
        assert.match(file.suggestedFilename(),/^netdisk-preflight-.*\.json$/)
        const text=await readFile(await file.path(),'utf8')
        for(const privateData of [root,host,'preflightId','extra-secret','password','token',
          process.env.NETDISK_TEST_PASSWORD,process.env.NETDISK_PEER_PASSWORD])assert(!text.includes(privateData))
        return JSON.parse(text)
      }
      if(!push)await page.setViewportSize({width:1280,height:900})
      await retry.focus()
      await page.keyboard.press('Enter')
      await page.getByText(/发现阻塞项/).waitFor()
      const panel=page.locator('.inspection')
      await panel.getByLabel('严重程度').selectOption('ERROR')
      await panel.getByLabel('问题来源').selectOption('DESTINATION')
      await panel.getByLabel('问题类型').selectOption('DESTINATION_TYPE_CONFLICT')
      await panel.getByRole('button',{name:/查看样例/}).tap()
      const search=panel.getByLabel('搜索样例')
      await search.fill('no-match')
      await panel.getByText(/匹配 0 条样例/).waitFor()
      await search.fill(basename(first))
      await panel.getByText(/需要目录，实际为普通文件/).first().waitFor()
      assert(await page.evaluate(()=>document.documentElement.scrollWidth<=innerWidth))
      // Exercise the copy action without touching the machine's clipboard.
      await page.evaluate(()=>Object.defineProperty(navigator,'clipboard',{
        configurable:true,value:{writeText:async text=>{window.copiedEntry=text}}
      }))
      await panel.getByRole('button',{name:'复制相对路径'}).first().tap()
      await panel.getByText(/已复制相对路径/).waitFor()
      const relative=await page.evaluate(()=>window.copiedEntry)
      const data=await download()
      assert(relative.startsWith(basename(first))&&data.issues.some(i=>i.entry===relative))
      assert(data.issueGroupsComplete&&+data.errors>0&&+data.warnings>0)
      assert(data.issues.some(i=>i.conflictSegment===0&&i.actual==='REGULAR'))
      assert(data.issues.some(i=>i.severity==='WARNING'))
      assert.equal(await readFile(join(target,basename(first)),'utf8'),'keep')
      await panel.getByRole('button',{name:'清除筛选'}).click()
      assert.equal(await panel.getByLabel('问题类型').inputValue(),'')
      if(!push){
        const url='**/service/transfer/preflight/'+op
        await page.route(url,async route=>{
          const json=await (await route.fetch()).json()
          for(const key of ['issueGroupsComplete','omittedIssues','omittedPaths','issueGroups'])delete json[key]
          json.issues=json.issues.slice(0,1)
          json.truncated=true
          json.issues[0].token=json.password='extra-secret'
          await route.fulfill({json})
        })
        await retry.click()
        await panel.getByText(/分类统计不完整/).waitFor()
        const partial=await download()
        assert(!partial.issueGroupsComplete&&partial.issueGroups[0].origin==='UNKNOWN'&&+partial.omittedIssues>0)
        await page.unroute(url)
      }
      console.log('PASS',op,'retry, type/parent, filters, download and privacy')
      await page.getByLabel('保存路径').fill(join(root,'changed'))
      await panel.waitFor({state:'hidden'})
      continue
    }
    const sent=page.waitForRequest('**/service/transfer/'+op)
    await start.tap()
    const request=(await sent).postDataJSON()
    assert(!("compareContent" in request))
    if(skipping){
      assert(!('destination' in request))
      if(incremental){
        if(resumeArchive)assert.deepEqual(request.resumeDestination,{directory:join(root,'web-'+op),policy:'overwrite-if-different',delta:false,previousTask:''})
        else assert.deepEqual(delta?request.deltaDestination:request.incrementalDestination,{directory:join(root,'web-'+op),policy:'overwrite-if-different'})
        assert(!('overwriteIfDifferentDestination' in request))
      }else assert.equal(comparing?request.overwriteIfDifferentDestination:request.skipExistingDestination,join(root,'web-'+op))
    }
    const selection=push?request:request.peerArchive
    assert(!('paths' in selection)&&!('password' in selection))
    assert.deepEqual(selection.tree,{basePath:base,paths})
    assert.equal(selection.preserveLinks,links||undefined)
    assert.equal(selection.linkFallback,links?'copy':undefined)
    const row=page.getByRole('article',{name:(push?'批量上传 ':'下载并解压 ')+request.taskId})
    await row.getByText('已完成',{exact:true}).waitFor()
    if(comparing){
      await row.getByText('任务详情',{exact:true}).tap()
      if(incremental){
        if(resumeArchive)await row.getByText('归档恢复会话',{exact:true}).waitFor()
        await row.getByText('复用原文件',{exact:true}).waitFor()
        await row.getByText(/2 个文件，省去 2 字节/).waitFor()
        await row.getByText(delta?'块级重建':'实际打包',{exact:true}).waitFor()
      }
      await row.getByText('实际新建',{exact:true}).waitFor()
      await row.getByText('实际覆盖',{exact:true}).waitFor()
      if(delta)await row.getByText(/1 个文件，复用 64 个块/).waitFor()
      else await row.getByText(/1 个文件，1048953 字节/).waitFor()
      assert.deepEqual(await readFile(join(root,'web-'+op,basename(first),'1')),await readFile(join(first,'1')))
      console.log('PASS browser',op,'comparison, dismiss and accept conditional overwrite')
    }else if(skipping){
      await row.getByText('任务详情',{exact:true}).tap()
      await row.getByText(/1 个文件，1048953 字节/).waitFor()
      assert.equal(await readFile(join(root,'web-'+op,basename(first),'1'),'utf8'),'keep')
      console.log('PASS browser',op,'skip preview, submission and receipt')
    }
    if(links){
      await row.getByText('任务详情',{exact:true}).tap()
      await row.getByText('软链接 2 个，硬链接 1 个',{exact:true}).waitFor()
    }
    assert(await page.evaluate(()=>document.documentElement.scrollWidth<=innerWidth))
  }
  assert.deepEqual(errors,[])
  assert.deepEqual(requests,[])
  console.log(checking?'PASS archive preflight, invalidation, no submission':mode==='links'?'PASS mobile archive upload, pull and link receipts':
    'PASS mobile relative archive upload and pull, compatibility switches and semicolons')
}finally{await close()}
