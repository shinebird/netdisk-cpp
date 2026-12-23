import assert from 'node:assert/strict'
import {openBrowser} from './edge.mjs'

const [origin,id]=process.argv.slice(2)
const {browser,close}=await openBrowser()
const errors=[],writes=[]
async function open(mobile){
  const ctx=await browser.newContext({ignoreHTTPSErrors:true,hasTouch:mobile,
    viewport:mobile?{width:390,height:844}:{width:1260,height:880}})
  ctx.setDefaultTimeout(20000)
  const page=await ctx.newPage()
  page.on('pageerror',e=>errors.push(e.message))
  page.on('request',r=>{
    if(r.url().endsWith('/service/transfer/limit'))writes.push(r.postDataJSON())
  })
  await page.goto(origin+'/user/login')
  await page.getByLabel('用户名').fill('user')
  await page.getByLabel('密码').fill(process.env.NETDISK_TEST_PASSWORD)
  await Promise.all([page.waitForURL('**/user/files'),page.getByRole('button',{name:'登录',exact:true}).click()])
  await page.goto(origin+'/user/transferTasks')
  await page.getByText('实时同步中',{exact:true}).waitFor()
  return page
}
const button=(view,name)=>view.getByRole('button',{name,exact:true})
const card=page=>page.getByRole('article',{name:'下载并解压 '+id})
try{
  const a=await open(false),b=await open(true)
  const first=card(a),second=card(b)
  await button(first,'调整限速').click()
  await button(second,'调整限速').tap()
  await first.getByLabel('速率单位').selectOption('KiB/s')
  const input=first.getByLabel('传输限速',{exact:true})
  await input.fill('-1')
  assert.ok(await button(first,'保存限速').isDisabled())
  await input.fill('2')
  await button(first,'保存限速').click()
  await second.getByText('限速已更新，请取消后重新调整。').waitFor()
  assert.ok(await button(second,'保存限速').isDisabled())
  await button(second,'取消').tap()
  await button(second,'调整限速').tap()
  await second.getByLabel('传输限速',{exact:true}).fill('0')
  await button(second,'保存限速').tap()
  await second.getByRole('button',{name:'调整限速'}).or(second.getByText(/已成功|已完成|成功/).first()).first().waitFor()
  assert.deepEqual(writes.map(x=>[x.limitVersion,x.limitBytesPerSecond]),[[1,2048],[2,0]])
  assert.deepEqual(errors,[])
  console.log('PASS task rate updates, stale editor and mobile clear')
}finally{await close()}
