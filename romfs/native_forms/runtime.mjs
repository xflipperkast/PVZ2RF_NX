import * as DOM from './vendor/linkedom-0.18.14.mjs';

// Native text/control projection; no browser, network, filesystem or layout engine.
export function createForm(html, native, javascript) {
  let parsed=DOM.parseHTML(html);
  if(parsed.document.documentElement?.localName!=='html')
    parsed=DOM.parseHTML('<!doctype html><html><head></head><body>'+html+'</body></html>');
  const document=parsed.document, Image=parsed.Image, Observer=parsed.MutationObserver,events=new DOM.EventTarget();
  const timers=new Map(), controls=new Map(), handles=new WeakMap(), clickListeners=new WeakSet();
  const wheels=new Map(), closedGroups=new WeakSet(), trusted=new WeakSet();
  let nextTimer=1,nextHandle=1,gesture=false,activeGroup=null,projectionCache=null,dirty=true,cachedRows=null;
  const dateInputs=new WeakSet();
  new Observer(()=>{dirty=true;}).observe(document,{subtree:true,childList:true,attributes:true,characterData:true});
  function later(fn,delay=0,...args){
    if(typeof fn!=='function')throw new TypeError('Native forms require function timer callbacks');
    if(timers.size>=256)throw new RangeError('Native form timer limit');
    const id=nextTimer++;timers.set(id,{fn,args,when:native.now()+Math.max(0,Number(delay)||0)});return id;
  }
  Object.assign(globalThis,{window:globalThis,self:globalThis,document,Image,
    navigator:{userAgent:'APK64 Native Forms',language:'en'},innerWidth:1280,innerHeight:720,devicePixelRatio:1,
    console:{log:(...a)=>native.log(a.join(' ')),warn:(...a)=>native.log(a.join(' ')),error:(...a)=>native.log(a.join(' '))},
    setTimeout:later,clearTimeout:id=>timers.delete(id),
    requestAnimationFrame:fn=>later(()=>fn(native.now()),16),cancelAnimationFrame:id=>timers.delete(id),
    addEventListener:events.addEventListener.bind(events),removeEventListener:events.removeEventListener.bind(events),
    dispatchEvent:events.dispatchEvent.bind(events)});
  for(const name of Object.keys(DOM))if(/^(HTML|SVG|Element|Event|CustomEvent|Node|Document|DOMParser)/.test(name))globalThis[name]=DOM[name];
  Object.defineProperty(document,'defaultView',{value:globalThis});
  const innerText=Object.getOwnPropertyDescriptor(DOM.Element.prototype,'innerText');
  Object.defineProperty(DOM.HTMLElement.prototype,'innerText',{get:innerText.get,set(value){this.textContent=String(value);},configurable:true});
  const add=DOM.EventTarget.prototype.addEventListener,dispatch=DOM.EventTarget.prototype.dispatchEvent;
  DOM.EventTarget.prototype.addEventListener=function(type,fn,options){
    if(type==='click'||type==='touchend')clickListeners.add(this);
    return add.call(this,type,fn,options);
  };
  DOM.EventTarget.prototype.dispatchEvent=function(event){
    if(!Object.hasOwn(event,'isTrusted'))Object.defineProperty(event,'isTrusted',{value:trusted.has(event)});
    return dispatch.call(this,event);
  };
  function bindInline(el){
    if(!javascript)return;
    for(const a of el.attributes)if(/^on[a-z]+$/.test(a.name)&&el[a.name]?.nativeSource!==a.value){
      const fn=Function('event',a.value);fn.nativeSource=a.value;el[a.name]=fn;
    }
  }
  function specificity(selector){
    return (selector.match(/#[\w-]+/g)||[]).length*10000+
      (selector.match(/\.[\w-]+|\[[^\]]+\]|:(?!:)[\w-]+/g)||[]).length*100+
      (selector.match(/(?:^|[\s>+~])(?:[a-z][\w-]*)/gi)||[]).length;
  }
  function mediaMatches(text){
    if(!text||text==='all'||text==='screen')return true;
    if(/\bprint\b/.test(text))return false;
    return !Array.from(text.matchAll(/\((min|max)-(width|height):\s*([\d.]+)px\)/g)).some(m=>{
      const size=m[2]==='width'?innerWidth:innerHeight;return m[1]==='min'?size<+m[3]:size>+m[3];
    })&&!(/orientation:\s*portrait/.test(text)&&innerWidth>=innerHeight)&&
      !(/orientation:\s*landscape/.test(text)&&innerWidth<innerHeight);
  }
  function style(el){
    if(projectionCache?.has(el))return projectionCache.get(el);
    const result={},priorities=new Map();let order=0;
    function apply(declarations,rank){
      for(let i=0;i<declarations.length;i++){
        const key=declarations[i],value=declarations.getPropertyValue(key);
        const important=typeof declarations.getPropertyPriority==='function'?declarations.getPropertyPriority(key)==='important':/\s*!important\s*$/i.test(value);
        const priority=(important?1e15:0)+rank;
        if(priority>=(priorities.get(key)??-1)){result[key]=value.replace(/\s*!important\s*$/i,'');priorities.set(key,priority);}
      }
    }
    function rules(list){for(const rule of list){
      if(rule.selectorText){
        for(const selector of rule.selectorText.split(',')){
          if(/::|:(?:before|after|first-line|first-letter)\b/.test(selector))continue;
          if(el.matches(selector))apply(rule.style,specificity(selector)*1000+order);
        }
        order++;
      }else if(rule.cssRules&&(!rule.media||mediaMatches(rule.media.mediaText)))rules(rule.cssRules);
    }}
    for(const sheet of document.querySelectorAll('style'))rules(sheet.sheet.cssRules);
    apply(el.style,1e12);
    const computed=new Proxy(result,{get:(target,key)=>{
      if(key==='getPropertyValue')return name=>target[name]||'';
      const name=String(key).replace(/[A-Z]/g,c=>'-'+c.toLowerCase());
      return target[name]||({display:'block',visibility:'visible','pointer-events':'auto'}[name])||'';
    }});
    projectionCache?.set(el,computed);return computed;
  }
  globalThis.getComputedStyle=style;
  function visible(el){
    for(let p=el;p&&p.nodeType===1;p=p.parentElement){
      const css=style(p);
      if(p.hidden||closedGroups.has(p)||css.display==='none'||css.visibility==='hidden'||css.visibility==='collapse')return false;
    }return true;
  }
  function navigation(url,main){native.navigate(String(url),main,gesture);}
  let location='about:blank';
  globalThis.location={get href(){return location;},set href(value){navigation(value,true);},protocol:'about:'};
  Object.defineProperty(DOM.HTMLIFrameElement.prototype,'src',{configurable:true,
    get(){return this.getAttribute('src')||'about:blank';},set(value){navigation(value,false);}});
  const setAttribute=DOM.Element.prototype.setAttribute;
  DOM.Element.prototype.setAttribute=function(name,value){
    if(this instanceof DOM.HTMLIFrameElement&&String(name).toLowerCase()==='src')navigation(value,false);
    else setAttribute.call(this,name,value);
  };
  function wheelGroup(el){while(el.parentElement&&el.parentElement!==document.body)el=el.parentElement;return el;}
  function installWheels(){
    const original=globalThis.BScroll;
    if(!original||original.nativeForms||typeof original.prototype?.wheelTo!=='function'||typeof original.prototype?.getSelectedIndex!=='function')return;
    function Wheel(wrapper,options={}){
      if(!options.wheel)throw new Error('Native forms support BetterScroll wheel mode only');
      this.wrapper=typeof wrapper==='string'?document.querySelector(wrapper):wrapper;
      if(!this.wrapper)throw new Error('BetterScroll wrapper was not found');
      const opts=typeof options.wheel==='object'?options.wheel:{};
      this.itemClass=opts.wheelItemClass||'wheel-item';this.disabledClass=opts.wheelDisabledItemClass||'wheel-disabled-item';
      this.listeners=new Map();this.selectedIndex=0;this.destroyed=false;
      wheels.set(this.wrapper,this);activeGroup=wheelGroup(this.wrapper);closedGroups.delete(activeGroup);
      this.wheelTo(opts.selectedIndex||0);
    }
    Wheel.nativeForms=true;
    Wheel.prototype={
      items(){return Array.from(this.wrapper.querySelectorAll('.'+this.itemClass));},
      getSelectedIndex(){return this.selectedIndex;},
      wheelTo(index){
        if(this.destroyed)throw new Error('BetterScroll wheel is destroyed');
        const items=this.items();index=Math.max(0,Math.min(items.length-1,Math.trunc(Number(index)||0)));
        this.selectedIndex=items[index]?.classList.contains(this.disabledClass)?-1:index;
        later(()=>{if(!this.destroyed)for(const callback of this.listeners.get('scrollEnd')||[])callback.call(this);});
      },
      on(name,fn){if(!this.listeners.has(name))this.listeners.set(name,new Set());this.listeners.get(name).add(fn);return this;},
      off(name,fn){if(fn)this.listeners.get(name)?.delete(fn);else this.listeners.delete(name);return this;},
      once(name,fn){const once=(...a)=>{this.off(name,once);fn.apply(this,a);};return this.on(name,once);},
      destroy(){this.destroyed=true;this.listeners.clear();wheels.delete(this.wrapper);
        const group=wheelGroup(this.wrapper);if(!Array.from(wheels.keys()).some(el=>wheelGroup(el)===group)){closedGroups.add(group);activeGroup=null;}}
    };
    globalThis.BScroll=Wheel;
  }
  function installDatePicker(){
    const original=globalThis.DatePicker,proto=original?.prototype;
    if(!proto||original.nativeForms||typeof proto.baseData!=='function'||typeof proto.createUI!=='function')return;
    // Read the widget's declared format; numeric option ranges cannot identify a date field.
    function DatePicker(options){
      original.call(this,options);
      const el=typeof this.config?.el==='string'?document.querySelector(this.config.el):this.config?.el;
      if(el&&!el.getAttribute('aria-label'))el.setAttribute('aria-label','Date ('+this.config.format+')');
      if(el)dateInputs.add(el);
    }
    DatePicker.prototype=proto;DatePicker.nativeForms=true;
    const create=proto.createUI;
    proto.createUI=function(...args){
      const result=create.apply(this,args),ids=this.baseData().domId;
      for(const [token,caption] of Object.entries({YYYY:'Year',MM:'Month (01–12)'})){
        const el=ids?.[token]&&document.getElementById(ids[token]);
        if(el&&!el.getAttribute('aria-label'))el.setAttribute('aria-label',caption);
      }
      return result;
    };
    globalThis.DatePicker=DatePicker;
  }
  function evaluate(code){dirty=true;const result=(0,eval)(String(code));installWheels();installDatePicker();return result;}
  if(javascript){
    for(const script of Array.from(document.querySelectorAll('script'))){
      const type=(script.getAttribute('type')||'').toLowerCase();
      if(script.hasAttribute('src'))throw new Error('External scripts are unavailable in native forms');
      if(type==='module')throw new Error('Module scripts are unavailable in inline native forms');
      if(!type||type==='text/javascript'||type==='application/javascript'){
        try{evaluate(script.textContent);}catch(error){native.error(String(error));}
      }
    }
    for(const el of document.querySelectorAll('*'))bindInline(el);
    try{document.dispatchEvent(new DOM.Event('DOMContentLoaded'));}catch(error){native.error(String(error));}
    try{events.dispatchEvent(new DOM.Event('load'));if(typeof globalThis.onload==='function')globalThis.onload(new DOM.Event('load'));}
    catch(error){native.error(String(error));}
  }
  function handle(el){if(!handles.has(el))handles.set(el,nextHandle++);const id=handles.get(el);controls.set(id,el);return id;}
  function label(el){return el.getAttribute('aria-label')||el.getAttribute('title')||el.innerText?.trim()||'';}
  function clickable(el){return javascript&&(typeof el.onclick==='function'||clickListeners.has(el))||el.localName==='button'||el.localName==='a'&&el.hasAttribute('href');}
  function project(choice=0){
    for(const [id,el] of controls)if(!el.isConnected)controls.delete(id);
    if(choice){
      const el=controls.get(choice),wheel=wheels.get(el);
      const options=wheel?wheel.items():el?.localName==='select'?Array.from(el.options):[];
      return options.map((option,index)=>({id:choice,index,kind:'option',text:(option.innerText||option.textContent).trim(),
        selected:wheel?wheel.selectedIndex===index:!!option.selected,
        enabled:wheel?!option.classList.contains(wheel.disabledClass):!option.matches(':disabled')}));
    }
    const result=[];
    function emit(el,kind,text,extra={}){
      if(result.length>=256)throw new RangeError('Native form exceeds 256 text/control rows');
      result.push({id:kind==='text'?0:handle(el),kind,text,enabled:!el.disabled&&style(el).pointerEvents!=='none',...extra});
    }
    function textOf(node){return node.nodeType===3?node.textContent:node.nodeType===1&&visible(node)?node.localName==='br'?' ':Array.from(node.childNodes,textOf).join(''):'';}
    function walk(node,suppressText=false){
      if(node.nodeType===3){const text=node.textContent.replace(/\s+/g,' ').trim();if(text&&!suppressText)emit(node.parentElement,'text',text);return;}
      if(node.nodeType!==1||/^(script|style|head|meta|link|template)$/.test(node.localName)||!visible(node))return;
      bindInline(node);
      const wheel=wheels.get(node);
      if(wheel){const options=wheel.items();
        const caption=node.getAttribute('aria-label')||node.title||'Choose a value ('+(options[1]?.innerText||'').trim()+' … '+(options.at(-1)?.innerText||'').trim()+')';
        emit(node,'choice',caption,{value:options[wheel.selectedIndex]?.innerText||''});return;}
      if(node.localName==='input'||node.localName==='textarea'){
        const type=(node.type||'text').toLowerCase();if(type==='hidden')return;
        if(node.readOnly||node.hasAttribute('readonly')){
          if(clickable(node))emit(node,'click',label(node)||node.placeholder||'Choose a value',{value:node.value||'',input:dateInputs.has(node)});
          else emit(node,'text',node.value||'');
        }else if(type==='button'||type==='submit')emit(node,'click',node.value||label(node));
        else if(type==='checkbox'||type==='radio')emit(node,'toggle',label(node)||node.name||'Choice',{value:node.checked?'ON':'OFF'});
        else if(['text','number','tel','password','email','url','search'].includes(type)||node.localName==='textarea')
          emit(node,'keyboard',label(node)||node.placeholder||node.name||'Text input',{value:node.value||'',numeric:type==='number'||type==='tel',password:type==='password',multiline:node.localName==='textarea'});
        else throw new Error('Native input type is unavailable: '+type);
        return;
      }
      if(node.localName==='select'){emit(node,'choice',label(node)||node.name||'Choose a value',{value:node.value||''});return;}
      if(clickable(node)&&label(node)&&!Array.from(node.querySelectorAll('input,select,textarea,button')).length){emit(node,'click',label(node));return;}
      if(!suppressText&&/^(p|div)$/.test(node.localName)&&Array.from(node.querySelectorAll('*')).every(el=>/^(a|span|b|strong|em|u|i|br)$/.test(el.localName))){
        const text=textOf(node).replace(/\s+/g,' ').trim();if(text)emit(node,'text',text);
        suppressText=true;
      }
      for(const child of node.childNodes)walk(child,suppressText);
    }
    walk(activeGroup?.isConnected?activeGroup:document.body);return result;
  }
  function fire(el,type){const event=new DOM.Event(type,{bubbles:true,cancelable:true});trusted.add(event);return el.dispatchEvent(event);}
  function activate(id,value){
    const el=controls.get(id);if(!el||!el.isConnected||!visible(el)||el.disabled||style(el).pointerEvents==='none')throw new Error('Native form control is no longer actionable');
    dateInputs.delete(el);
    gesture=true;dirty=true;
    try{
      const wheel=wheels.get(el);
      if(wheel){const index=Number(value),option=wheel.items()[index];if(!option||option.classList.contains(wheel.disabledClass))throw new Error('Invalid wheel selection');wheel.wheelTo(index);}
      else if(el.localName==='select'){const option=el.options[Number(value)];if(!option||option.matches(':disabled'))throw new Error('Invalid select option');for(const item of el.options)item.selected=false;option.selected=true;fire(el,'input');fire(el,'change');}
      else if(value!==undefined){if(el.readOnly||el.hasAttribute('readonly'))throw new Error('Read-only input');el.value=String(value);fire(el,'input');fire(el,'change');}
      else if(el.type==='checkbox'||el.type==='radio'){el.checked=!el.checked;fire(el,'click');fire(el,'input');fire(el,'change');}
      else {const proceed=fire(el,'click');if(proceed&&el.localName==='a'&&el.hasAttribute('href'))navigation(el.getAttribute('href'),true);}
    }finally{gesture=false;}
  }
  return {evaluate,snapshot(choice=0){
    if(!choice&&!dirty&&cachedRows)return cachedRows;
    projectionCache=new WeakMap();try{const rows=project(choice);if(!choice){cachedRows=rows;dirty=false;}return rows;}finally{projectionCache=null;}
  },activate,pump(){
    let count=0;for(const [id,timer] of timers){if(timer.when<=native.now()){dirty=true;timers.delete(id);timer.fn(...timer.args);if(++count===32)break;}}
  }};
}
