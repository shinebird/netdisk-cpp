import assert from 'node:assert/strict'
import {openBrowser} from './edge.mjs'

const [origin,source,destination,digest,large,peer,port]=process.argv.slice(2)
const {browser,close}=await openBrowser()
try{
  const page=await browser.newPage({ignoreHTTPSErrors:true,hasTouch:true,viewport:{width:390,height:844}})
  page.setDefaultTimeout(18000)
  const failures=[]
  page.on('pageerror',e=>failures.push(e.message))
  const button=name=>page.getByRole('button',{name,exact:true})
  await page.goto(origin+'/user/login')
  await page.getByLabel('用户名').fill('user')
  await page.getByLabel('密码').fill(process.env.NETDISK_TEST_PASSWORD)
  await Promise.all([page.waitForURL('**/user/files'),button('登录').click()])
  await page.getByLabel('目录路径').fill(source)
  await button('转到').click()
  await page.getByLabel('选择 clang',{exact:true}).check()
  await button('完整性核验').focus()
  await page.keyboard.press('Enter')
  await page.getByLabel('核验方式').selectOption('checksum')
  await page.getByLabel('预期 SHA-256').fill(digest)
  await button('开始核验').tap()
  await page.getByText(/核验一致 ·/).waitFor()
  const pending=page.waitForEvent('download')
  await button('导出 JSON 报告').click()
  const saved=await pending
  const parts=[]
  for await(const part of await saved.createReadStream())parts.push(part)
  assert.equal(JSON.parse(Buffer.concat(parts).toString()).actualSha256,digest)
  await page.getByLabel('预期 SHA-256').fill('0'.repeat(64))
  await button('开始核验').click()
  await page.getByText(/发现差异 ·/).waitFor()
  await page.getByLabel('筛选明细').selectOption('CONTENT_MISMATCH')
  for(const route of ['batchUploadFiles','downloadAndExtract']){
    await page.goto(origin+'/user/'+route)
    await button('完整性核验').tap()
    await page.getByLabel('源路径（本网盘）').fill(source)
    await page.getByLabel('目标路径（本网盘）').fill(destination)
    await button('开始核验').click()
    await page.getByText(/核验一致 ·/).waitFor()
    const panel=page.locator('.verify-body')
    assert(await panel.evaluate(e=>e.scrollWidth<=e.clientWidth+1))
  }
  await page.getByLabel('核验方式').selectOption('peer')
  await page.getByLabel('对端主机与 HTTPS 端口').fill(new URL(peer).host)
  await page.getByLabel('对端账号').fill('user')
  for(const grpc of Number(port)?[false,true]:[false]){
    if(grpc){
      await page.getByLabel('核验协议').selectOption({label:'gRPC'})
      await page.getByLabel('对端 gRPC 端口').fill(port)
    }
    await page.getByLabel('对端密码').fill(process.env.NETDISK_PEER_PASSWORD)
    await button('开始核验').click()
    await page.getByText(/核验一致 ·/).waitFor()
    assert.equal(await page.getByLabel('对端密码').inputValue(),'')
  }
  await page.getByLabel('核验方式').selectOption('local')
  await page.getByLabel('源路径（本网盘）').fill(large)
  await page.getByLabel('目标路径（本网盘）').fill(large)
  await page.route('**/service/websocket/ticket',route=>route.abort())
  const status=page.waitForResponse('**/service/file/verify/status')
  await button('开始核验').click()
  assert.equal((await status).status(),200)
  const cancelled=page.waitForResponse('**/service/file/verify/cancel')
  await button('取消核验').click()
  assert.equal((await cancelled).status(),200)
  await page.getByText(/已发送取消请求|已取消核验/).waitFor()
  await page.unroute('**/service/websocket/ticket')
  const run=page.waitForRequest('**/service/file/verify/run')
  await button('开始核验').click()
  const call=await run
  const {verificationId}=call.postDataJSON()
  const {username,token}=call.headers()
  const state=async()=>{
    const res=await page.request.post(origin+'/service/file/verify/status',{headers:{username,token},data:{verificationId}})
    assert.equal(res.status(),200)
    return (await res.json()).state
  }
  const active=async()=>{
    const deadline=Date.now()+7000
    let s
    do{s=await state()}while(Date.now()<deadline&&s==='RESERVED')
    assert.equal(s,'RUNNING')
  }
  await active()
  await page.reload()
  const deadline=Date.now()+7000
  let final
  do{final=await state()}while(Date.now()<deadline&&['RUNNING','CANCELLING'].includes(final))
  assert.equal(final,'CANCELLED')
  console.log('PASS browser peer verification, status fallback, cancel and reload')
  assert.deepEqual(failures,[])
  console.log('PASS browser checksum, mismatch, export, mobile and both transfer pages')
}finally{await close()}
