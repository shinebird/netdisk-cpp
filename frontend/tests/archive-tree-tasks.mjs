import assert from 'node:assert/strict'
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
  if(mode==='links'){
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
    const links=mode==='links'
    const paths=links?[first]:[first,second,empty]
    await input.fill(paths.join('\n'))
    const start=page.getByRole('button',{name:push?'开始上传':'开始下载'})
    if(push&&!links){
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
      await page.getByLabel('接收端无法创建链接时允许复制文件').check()
      assert.equal(await page.getByLabel('压缩格式').locator('option:checked').innerText(),'ZSTD')
    }else await page.getByText('甲/同名;1.txt',{exact:true}).waitFor()
    const sent=page.waitForRequest('**/service/transfer/'+op)
    await start.tap()
    const request=(await sent).postDataJSON()
    const selection=push?request:request.peerArchive
    assert(!('paths' in selection)&&!('password' in selection))
    assert.deepEqual(selection.tree,{basePath:base,paths})
    assert.equal(selection.preserveLinks,links||undefined)
    assert.equal(selection.linkFallback,links?'copy':undefined)
    const row=page.getByRole('article',{name:(push?'批量上传 ':'下载并解压 ')+request.taskId})
    await row.getByText('已完成',{exact:true}).waitFor()
    if(links){
      await row.getByText('任务详情',{exact:true}).tap()
      await row.getByText('软链接 2 个，硬链接 1 个',{exact:true}).waitFor()
    }
    assert(await page.evaluate(()=>document.documentElement.scrollWidth<=innerWidth))
  }
  assert.deepEqual(errors,[])
  console.log(mode==='links'?'PASS mobile archive upload, pull and link receipts':
    'PASS mobile relative archive upload and pull, compatibility switches and semicolons')
}finally{await close()}
