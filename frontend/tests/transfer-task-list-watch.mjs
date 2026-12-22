import assert from 'node:assert/strict'
import {openBrowser} from './edge.mjs'

const [origin,source,destination]=process.argv.slice(2)
const {browser,close}=await openBrowser()
try{
  const context=await browser.newContext({ignoreHTTPSErrors:true,hasTouch:true,viewport:{width:390,height:844}})
  context.setDefaultTimeout(12000)
  const page=await context.newPage()
  const errors=[],sockets=[]
  let queries=0
  page.on('pageerror',e=>errors.push(e.message))
  page.on('request',r=>{if(r.url().endsWith('/service/transfer/list'))queries++})
  page.on('websocket',ws=>sockets.push(new URL(ws.url()).pathname))
  await page.addInitScript(()=>{
    window.WebSocket=class extends WebSocket{
      constructor(...args){
        super(...args)
        if(this.url.endsWith('/transferTasks/websocket'))window.currentList=this
      }
    }
  })
  await page.goto(origin+'/user/login')
  await page.getByLabel('用户名').fill('user')
  await page.getByLabel('密码').fill(process.env.NETDISK_TEST_PASSWORD)
  await Promise.all([page.waitForURL('**/user/files'),page.getByRole('button',{name:'登录',exact:true}).click()])
  await page.goto(origin+'/user/transferTasks')
  const connected=page.getByText('实时同步中',{exact:true})
  await connected.waitFor()
  const before=queries
  const create=()=>page.evaluate(async({source,destination})=>{
    const taskId=crypto.randomUUID().replaceAll('-','')
    const reply=await fetch('/service/transfer/extract',{method:'POST',
      headers:{'Content-Type':'application/json',username:localStorage.username,Token:localStorage.Token},
      body:JSON.stringify({source,destination:destination+taskId,taskId})})
    if(reply.status!==202)throw new Error(String(reply.status))
    return taskId
  },{source,destination})
  const row=id=>page.getByRole('article',{name:'下载并解压 '+id,exact:true})
  const ids=[await create(),await create()]
  for(const id of ids)await row(id).getByText('实时更新',{exact:true}).waitFor()
  assert.equal(await page.getByText('查看实时进度').count(),0)
  await page.waitForTimeout(5600)
  assert.equal(queries,before)
  const path='/webSocket/transferTasks/websocket'
  assert.deepEqual(sockets,[path])
  assert.ok(await page.evaluate(()=>document.documentElement.scrollWidth<=innerWidth))
  console.log('PASS two live jobs, one socket, no periodic HTTPS list query, mobile layout')

  await page.evaluate(()=>window.currentList.close())
  await page.waitForFunction(()=>window.currentList.readyState===1)
  await connected.waitFor()
  assert.ok(queries>before)
  assert.deepEqual(sockets,[path,path])
  const legacy=await context.newPage()
  const oldSockets=[]
  legacy.on('pageerror',e=>errors.push(e.message))
  legacy.on('websocket',ws=>oldSockets.push(new URL(ws.url()).pathname))
  await legacy.route('**/service/capabilities',async route=>{
    const response=await route.fetch()
    const json=await response.json()
    delete json.taskListWebSocket
    await route.fulfill({response,json})
  })
  await legacy.goto(origin+'/user/transferTasks')
  await legacy.getByText('实时更新',{exact:true}).waitFor()
  assert.equal(await legacy.getByText('查看实时进度').count(),1)
  assert.equal(oldSockets.length,1)
  assert.ok(oldSockets[0].startsWith('/webSocket/downloadAndExtract/'))
  await legacy.close()
  console.log('PASS single-task fallback when the server lacks list capability')

  for(const id of ids){
    page.once('dialog',d=>d.accept())
    await row(id).getByRole('button',{name:'停止传输'}).tap()
    await row(id).getByText('已停止',{exact:true}).waitFor()
  }
  await page.route('**/service/websocket/ticket',route=>route.fulfill({status:401,body:''}))
  await page.evaluate(()=>window.currentList.close())
  await page.getByText('登录已失效或无权订阅，请重新登录。').waitFor()
  assert.equal(await page.getByText('定时刷新任务列表').count(),0)
  assert.deepEqual(errors,[])
  console.log('PASS list recovery and independent stop after reconnect')
}finally{await close()}
