// Exercise the compiled production touch controls with a fake DOM/clock.
// No WASM or browser required. Run: node test/unit/touch_one_hand_web.cjs
const assert = require('node:assert/strict');
const vm = require('node:vm');
const source = require('./web_test_source.cjs')();
const start = source.indexOf('function buildTouchControls()');
const end = source.indexOf('// TEST-SLICE-END: touch_one_hand_web.cjs', start);
assert.ok(start >= 0 && end > start);
const code = source.slice(start, end) + '\nglobalThis.resizeControls = buildTouchControls();';
const lifecycleStart = source.indexOf('document.addEventListener("visibilitychange"');
const lifecycleEnd = source.indexOf('TOUCH_MEDIA.addEventListener("change"', lifecycleStart);
assert.ok(lifecycleStart >= 0 && lifecycleEnd > lifecycleStart);
const lifecycleCode = source.slice(lifecycleStart, lifecycleEnd);
const shieldStart = source.indexOf('function setShieldEngaged(');
const shieldEnd = source.indexOf('window.setShieldEngaged = setShieldEngaged;', shieldStart);
assert.ok(shieldStart >= 0 && shieldEnd > shieldStart);
const shieldCode = source.slice(shieldStart, shieldEnd);
function harness(width=1000, height=600, hand=0) {
  let now = 1000, seq = 0;
  const timers = new Map(), joystick = [], keys = [], keyEvents = [];
  const element = () => {
    const el = { style: {}, handlers: {}, children: [], className: '',
      appendChild(child) { this.children.push(child); },
      addEventListener(k, f) { this.handlers[k] = f; },
      querySelector(selector) {
        return this.children.find(child => child.classList.contains(selector.slice(1)));
      },
    };
    el.classList = {
      contains: name => el.className.split(' ').includes(name),
      add(name) { if (!this.contains(name)) el.className += ' '+name; },
      remove(name) { el.className = el.className.split(' ').filter(x => x !== name).join(' '); },
      toggle(name, on) { if (on) this.add(name); else this.remove(name); },
    };
    return el;
  };
  const container = element();
  const bounds = {left:0, top:0, width, height};
  const context = {
    document: { getElementById: () => container, createElement: element, hidden: false,
      handlers: {}, addEventListener(k, f) { this.handlers[k] = f; } },
    canvas: { getBoundingClientRect: () => bounds,
      dispatchEvent: e => { keys.push([e.type, e.key]); keyEvents.push(e); } },
    window: { setTimeout(f, ms) { timers.set(++seq, { f, at: now + ms }); return seq; },
      clearTimeout(i) { timers.delete(i); },
      handlers: {}, addEventListener(k, f) { this.handlers[k] = f; } },
    Date: { now: () => now }, Math, Set,
    KeyboardEvent: class { constructor(type, options) { this.type = type; this.key = options.key; } },
    requestAnimationFrame() {}, Module: {},
    ResizeObserver: class { observe() {} disconnect() {} },
    _resizeObserver:null, _circleButtonEls:[], _menuOverlay:null,
    _teleportReady:true, setTeleportReady() {},
    _oneHand:true, _hand:hand, _tapFire:true, _promptOpen:false, _cardOpen:false, _cardSeq:0, _inMenuMode:false, _mineAvailable:false,
    _secondaryKind:-1, _shieldEngaged:false, _shieldEmpty:false,
    _holdRelease:null, _resetTouchGestures:null,
    _joyPlaceholderEls:[], _positionJoyPlaceholder:null,
    callTouchJoystick: (x, y) => joystick.push([x, y]),
  };
  vm.createContext(context); vm.runInContext(shieldCode + code + lifecycleCode, context);
  context.zone = container.querySelector(".joy-zone");
  context.resizeControls();
  return {
    context, keys, keyEvents, container, bounds,
    button(cls, type, id) {
      container.querySelector('.' + cls).handlers[type]({ preventDefault() {},
        changedTouches:[{ identifier:id }] });
    },
    pressed(cls) { return container.querySelector('.' + cls).classList.contains('pressed'); },
    send(type, x=500, y=400, id=1) {
      container.querySelector('.joy-zone').handlers[type]({ type, preventDefault() {},
        changedTouches:[{ identifier:id, clientX:x, clientY:y }] });
    },
    advance(ms) {
      const until = now + ms;
      for (;;) {
        const due = [...timers].filter(([, t]) => t.at <= until).sort((a,b) => a[1].at-b[1].at)[0];
        if (!due) break;
        now = due[1].at; timers.delete(due[0]); due[1].f();
      }
      now = until;
    },
    expect(x, y) {
      assert.ok(joystick.length);
      assert.ok(Math.abs(joystick.at(-1)[0]-x) < 1e-6);
      assert.ok(Math.abs(joystick.at(-1)[1]-y) < 1e-6);
    },
  };
}
const r = 600 * 0.24;
function steer(h, x=0, y=-.4) {
  h.send('touchstart'); h.advance(16);
  h.send('touchmove', 500+x*r, 400+y*r); h.expect(x, y); h.advance(80);
}
for (const horizontal of [-.6, .6]) for (const sign of [-1, 1]) {
  const h = harness(); steer(h, .3, sign*.4);
  h.send('touchmove', 500+horizontal*r, 400+sign*.7*r); h.advance(10);
  h.send('touchend'); h.expect(0, 0); h.advance(100);
  assert.ok(h.context._joyPlaceholderEls[1].style.cssText.includes(`top:${400+sign*.7*r}px`));
  assert.ok(h.context._joyPlaceholderEls[1].style.cssText.includes(`left:${500+horizontal*r}px`));
  for (let i=0; i<3; i++) {
    h.send('touchstart', 500+horizontal*r, 400+sign*.7*r); h.expect(horizontal, sign*.7);
    assert.equal(h.context._joyPlaceholderEls[1].style.left, `${500+horizontal*r}px`);
    h.advance(40);
    h.send('touchend'); h.expect(0, 0); h.advance(100);
  }
  assert.equal(h.keys.filter(([type,key]) => type === 'keydown' && key === ' ').length, 3);
  h.advance(399); h.expect(0, 0); // 499 ms after the final tap release
  assert.ok(h.context._joyPlaceholderEls[1].style.cssText.includes(`left:${500+horizontal*r}px`));
  h.advance(1); h.expect(0, 0);
  assert.match(h.context._joyPlaceholderEls[1].style.cssText, /left:500px;top:400px/);
  h.send('touchstart'); h.expect(0, 0); h.advance(40);
  h.send('touchend'); h.advance(5000); h.expect(0, 0);
  h.send('touchstart'); h.send('touchmove', 500, 400-.4*r);
  h.send('touchmove', 500, 400); h.send('touchend'); h.expect(0, 0);
  h.advance(100); h.send('touchstart'); h.expect(0, 0);
}
for (const cancelled of [false, true]) {
  const h = harness(); steer(h); h.send('touchend'); h.advance(100);
  h.send('touchstart', 500, 400-.4*r); h.expect(0, -.4);
  if (cancelled) {
    h.send('touchcancel'); h.expect(0, 0);
    assert.equal(h.keys.filter(([type,key]) => type === 'keydown' && key === ' ').length, 0);
  } else {
    h.context._tapFire = false; h.context._holdRelease(); h.expect(0, 0);
    h.send('touchend');
  }
  h.advance(100); h.send('touchstart'); h.expect(0, 0);
}
for (const [x,y] of [[0,0], [0,.4]]) {
  const h = harness(); steer(h);
  h.send('touchmove', 500+x*r, 400+y*r); h.advance(10);
  h.send('touchend'); h.advance(100); h.send('touchstart', 500, 400+y*r); h.expect(0, y);
}
{
  const h = harness(); steer(h);
  h.send('touchmove', 500, 400-.3*r); h.advance(60);
  h.send('touchend'); h.advance(100); h.send('touchstart', 500, 400-.3*r); h.expect(0, -.3);
  h.send('touchmove', 500, 400+.5*r); h.advance(10);
  h.send('touchend'); h.advance(100); h.send('touchstart', 500, 400+.5*r); h.expect(0, .5);
}

{
  const h = harness(); steer(h); h.send('touchend'); h.advance(500);
  h.send('touchstart'); h.expect(0, 0);
}

for (const x of [-.5, .5]) {
  const h = harness(); steer(h, x, 0); h.send('touchend'); h.expect(0, 0);
  h.advance(100); h.send('touchstart', 500+x*r, 400); h.expect(x, 0);
  h.send('touchmove', 500+(x+.11)*r, 400); h.expect(x, 0);
  h.send('touchend');
  h.advance(5000); h.expect(0, 0);
  assert.equal(h.keys.filter(([type,key]) => type === 'keydown' && key === ' ').length, 1);
}

// Backgrounding online never drops _tapFire. No finger is down to emit a
// touchcancel after release, so the page lifecycle must clear the snapshot.
for (const event of ['visibilitychange', 'pagehide']) {
  for (const heldFinger of [false, true]) {
    const h = harness(); steer(h); h.send('touchend'); h.advance(100);
    h.send('touchstart',500,400-.4*r); h.advance(40); h.send('touchend');
    h.advance(100); h.expect(0, 0);
    if (heldFinger) h.send('touchstart', 500, 400-.4*r, 7);
    if (event === 'visibilitychange') {
      h.context.document.hidden = true;
      h.context.document.handlers[event]();
    } else h.context.window.handlers[event]();
    h.expect(0, 0);
    h.context.document.hidden = false;
    h.advance(1000);
    h.send('touchstart', 500, 400, 8); h.expect(0, 0);
    // A new identifier must own the stick, even if the old finger never ended.
    h.send('touchmove', 500-.5*r, 400, 8); h.expect(-.5, 0);
  }
}

// Reset cancels a held primary and its double-tap chain, invalidates old
// long-press timers, and cannot turn a later stale release into a shot.
{
  const h = harness();
  h.send('touchstart'); h.advance(40); h.send('touchend'); h.advance(20);
  h.send('touchstart', 500, 400, 2);
  h.context._mineAvailable = true;
  h.context.window.handlers.pagehide();
  assert.deepEqual(h.keys.at(-1), ['keyup', ' ']);
  const at = h.keys.length;
  h.advance(1000); h.send('touchend', 500, 400, 2);
  assert.equal(h.keys.length, at);
  h.send('touchstart', 500, 400, 3);
  assert.equal(h.keys.length, at); // no stale fire-hold on the fresh press
}

// Repositioning the idle UI preserves the saved-direction preview.
{
  const h = harness(); steer(h); h.send('touchend'); h.advance(100);
  h.send('touchstart',500,400-.4*r); h.advance(40); h.send('touchend');
  const nub = h.context._joyPlaceholderEls[1];
  const heldStyle = nub.style.cssText;
  h.context._positionJoyPlaceholder();
  assert.equal(nub.style.cssText, heldStyle);
  h.send('touchstart'); h.send('touchcancel');
  assert.match(nub.style.cssText, /opacity:0.4/);
}


// Hidden pages can omit touchcancel. Reset each button's complete finger
// set, release the held key once, and accept a new press after resume.
for (const event of ['visibilitychange', 'pagehide']) {
  for (const [cls, key] of [['touch-mine', 'x'], ['touch-boost', 'e'],
                          ['touch-teleport', 't'], ['touch-pause', 'p'],
                          ['touch-shoot', ' ']]) {
    const h = harness();
    h.button(cls, 'touchstart', 11);
    h.button(cls, 'touchstart', 12);
    assert.deepEqual(h.keys, [['keydown', key]]);
    assert.ok(h.pressed(cls));
    if (event === 'visibilitychange') {
      h.context.document.hidden = true;
      h.context.document.handlers[event]();
      h.context.document.hidden = false;
    } else h.context.window.handlers[event]();
    assert.deepEqual(h.keys, [['keydown', key], ['keyup', key]]);
    assert.ok(!h.pressed(cls));
    // Reset is idempotent, and old touches cannot release a fresh hold.
    h.context._resetTouchGestures();
    h.button(cls, 'touchstart', 13);
    h.button(cls, 'touchend', 11);
    h.button(cls, 'touchcancel', 12);
    assert.deepEqual(h.keys.at(-1), ['keydown', key]);
    assert.ok(h.pressed(cls));
    h.button(cls, 'touchend', 13);
    assert.deepEqual(h.keys, [['keydown', key], ['keyup', key],
                              ['keydown', key], ['keyup', key]]);
    assert.ok(!h.pressed(cls));
  }
}

// Ordinary multi-finger holds still last until the final finger lifts.
{
  const h = harness();
  h.button('touch-mine', 'touchstart', 1);
  h.button('touch-mine', 'touchstart', 2);
  h.button('touch-mine', 'touchend', 1);
  assert.deepEqual(h.keys, [['keydown', 'x']]);
  h.button('touch-mine', 'touchcancel', 2);
  assert.deepEqual(h.keys, [['keydown', 'x'], ['keyup', 'x']]);
  h.button('touch-mine', 'touchend', 2);
  assert.equal(h.keys.length, 2);
}

function actionPositions(h) {
  return ['touch-mine', 'touch-boost', 'touch-teleport'].map(name => {
    const el = h.container.querySelector('.'+name);
    return { el, x:parseFloat(el.style.left), y:parseFloat(el.style.top),
      radius:parseFloat(el.style.width)/2 };
  });
}
function pressButton(button, type, id) {
  button.el.handlers[type]({ preventDefault() {},
    changedTouches:[{identifier:id, clientX:button.x, clientY:button.y}] });
}
// A slower lift/tap/rehold keeps the ring, nub and action cluster anchored.
{
  const h = harness(); steer(h, 0, -.4);
  const [base, nub] = h.context._joyPlaceholderEls;
  const placed = actionPositions(h).map(p => [p.x,p.y]);
  h.send('touchend'); h.expect(0, 0);
  assert.ok(nub.style.cssText.includes(`top:${400-.4*r}px`));
  h.advance(450);
  for (const [nx,ny] of [[-.4,-.6], [.4,-.6], [.4,.6]]) {
    const x=500+nx*r, y=400+ny*r;
    h.send('touchstart', x,y); h.expect(nx, ny);
    assert.match(base.style.cssText, /left:500px;top:400px/);
    assert.equal(nub.style.left, `${x}px`);
    assert.equal(nub.style.top, `${y}px`);
    assert.deepEqual(actionPositions(h).map(p => [p.x,p.y]), placed);
    h.send('touchmove', x+2,y+1); h.expect(nx, ny);
    h.advance(40); h.send('touchend',x,y); h.expect(0, 0); h.advance(450);
  }
  // Neutral input retains the base for the full window too.
  h.send('touchstart', 500,400); h.expect(0,0);
  assert.equal(nub.style.left, '500px');
  assert.equal(nub.style.top, '400px');
  h.send('touchend'); h.advance(499);
  h.send('touchstart',500+.5*r,400); h.expect(.5,0);
  h.send('touchmove',500-.5*r,400-.4*r); h.expect(-.5,-.4);
  h.advance(1000); // a held finger keeps the base even beyond 500 ms
  assert.match(base.style.cssText, /left:500px;top:400px/);
  assert.deepEqual(actionPositions(h).map(p => [p.x,p.y]), placed);
  h.send('touchend'); h.expect(0,0); h.advance(500);
  h.send('touchstart',650,420); h.expect(0,0);
  assert.match(base.style.cssText, /left:650px;top:420px/);
  h.send('touchmove',650+.3*r,420); h.expect(.3,0);
  assert.notDeepEqual(actionPositions(h).map(p => [p.x,p.y]), placed);
}
{
  const h = harness();
  const home = actionPositions(h).map(p => [p.x,p.y]);
  h.send('touchstart', 400, 500);
  const placed = actionPositions(h).map(p => [p.x,p.y]);
  assert.notDeepEqual(placed, home);
  h.send('touchmove', 450, 450);
  assert.deepEqual(actionPositions(h).map(p => [p.x,p.y]), placed);
  h.send('touchend');
  assert.deepEqual(actionPositions(h).map(p => [p.x,p.y]), placed);
  const boost = actionPositions(h)[1];
  pressButton(boost, 'touchstart', 2);
  assert.deepEqual(h.keys.at(-1), ['keydown', 'e']);
  h.advance(1500); // a held action keeps the base beyond the ordinary window
  h.send('touchstart', 100, 200, 3);
  h.send('touchmove', 130, 200, 3);
  assert.deepEqual(actionPositions(h).map(p => [p.x,p.y]), placed);
  pressButton(boost, 'touchend', 2);
  assert.deepEqual(h.keys.at(-1), ['keyup', 'e']);
  assert.deepEqual(actionPositions(h).map(p => [p.x,p.y]), placed);
  // A page hide cannot leave the action cluster frozen on a lost finger.
  pressButton(actionPositions(h)[0], 'touchstart', 4);
  h.context.window.handlers.pagehide();
  assert.deepEqual(actionPositions(h).map(p => [p.x,p.y]), home);
  h.send('touchstart', 700, 500, 5);
  assert.notDeepEqual(actionPositions(h).map(p => [p.x,p.y]), home);
  h.bounds.width = 600; h.bounds.height = 1000;
  h.context.resizeControls(); h.expect(0, 0);
  assert.deepEqual(actionPositions(h).map(p => [p.x,p.y]),
    actionPositions(harness(600,1000)).map(p => [p.x,p.y]));
}
for (const [width,height] of [[1000,600], [600,1000], [600,600]]) {
  for (const hand of [-1,0,1]) {
    const h = harness(width,height,hand);
    for (let ix=0; ix<=10; ++ix) for (let iy=0; iy<=10; ++iy) {
      const x=width*ix/10, y=height*iy/10;
      // These presses intentionally belong to zoom, so cannot relocate the stick.
      if ((hand<0 ? ix<=1 : ix>=9) && iy>=4 && iy<6) continue;
      h.send('touchstart',x,y);
      const buttons=actionPositions(h), R=Math.min(width,height)*.24;
      for (let i=0; i<buttons.length; ++i) {
        const p=buttons[i], eps=.01;
        assert.ok(p.x>=p.radius && p.x<=width-p.radius && p.y>=p.radius && p.y<=height-p.radius);
        assert.ok(Math.hypot(p.x-x,p.y-y)+eps>=R+p.radius, `stick overlap at ${width}x${height}/${hand}/${ix},${iy}`);
        const zx0=hand<0?0:width*.88, zx1=hand<0?width*.12:width;
        const dx=Math.max(zx0-p.x,p.x-zx1,0), dy=Math.max(height*.4-p.y,p.y-height*.6,0);
        assert.ok(Math.hypot(dx,dy)+eps>=p.radius);
        const pauseX=width*(hand<0?.125:.875), pauseY=height*.12;
        assert.ok(Math.hypot(p.x-pauseX,p.y-pauseY)+eps>=p.radius+Math.min(width,height)*.19*.62*.5);
        for (const q of buttons.slice(i+1)) assert.ok(Math.hypot(p.x-q.x,p.y-q.y)+eps>=p.radius+q.radius);
      }
      h.context._resetTouchGestures();
    }
  }
}

// Secondary/boost/teleport pin the base while held, then give a full
// second to return. Expiry, resets and ordinary release timing still work.
for (const cls of ['touch-mine', 'touch-boost', 'touch-teleport']) {
  for (const scenario of ['return', 'expire', 'reset', 'cancel']) {
    const h = harness();
    h.send('touchstart',400,500); h.send('touchmove',440,460);
    h.send('touchend'); h.advance(600);
    h.button(cls,'touchstart',2); h.advance(1500); h.expect(0,0);
    if (scenario === 'reset') h.context.window.handlers.pagehide();
    h.button(cls,scenario === 'cancel' ? 'touchcancel' : 'touchend',2);
    h.advance(scenario === 'return' ? 999 : scenario === 'expire' ? 1000 : 10);
    h.send('touchstart',430,470,3);
    if (scenario === 'return') {
      h.expect(30/r,-30/r);
      assert.match(h.context._joyPlaceholderEls[0].style.cssText,/left:400px;top:500px/);
      h.send('touchend',430,470,3); h.advance(500);
      h.send('touchstart',450,480,4); h.expect(0,0);
    } else h.expect(0,0);
  }
}

// Shield taps toggle once per button hold, retaining the one-second return.
{
  const h = harness(); steer(h); h.send('touchend'); h.advance(600);
  h.context._secondaryKind = 5;
  const mirror = on => h.context.setShieldEngaged(on);
  h.keys.length = 0;
  h.button('touch-mine', 'touchstart', 2);
  mirror(true);
  h.button('touch-mine', 'touchstart', 3); // another finger is the same hold
  h.advance(1500);
  h.button('touch-mine', 'touchend', 2);
  h.button('touch-mine', 'touchend', 3);
  assert.deepEqual(h.keys, [['keydown', 'x']]);
  assert.ok(h.container.querySelector('.touch-mine').classList.contains('engaged'));
  h.advance(999);
  h.send('touchstart', 500, 400-.4*r, 4); h.expect(0, -.4);
  h.send('touchmove', 550, 330, 4); h.send('touchend', 550, 330, 4);
  h.button('touch-mine', 'touchstart', 5); mirror(false);
  h.button('touch-mine', 'touchend', 5);
  assert.deepEqual(h.keys, [['keydown', 'x'], ['keyup', 'x']]);
  assert.ok(!h.container.querySelector('.touch-mine').classList.contains('engaged'));
  // Engine reset and equipment changes must not leave an independent latch.
  h.button('touch-mine', 'touchstart', 6); mirror(true);
  h.button('touch-mine', 'touchend', 6); mirror(false);
  h.button('touch-mine', 'touchstart', 7); mirror(true);
  h.context._secondaryKind = 0;
  h.button('touch-mine', 'touchend', 7);
  assert.deepEqual(h.keys.slice(-2), [['keydown', 'x'], ['keydown', 'x']]);
  h.context._resetTouchGestures();
  assert.deepEqual(h.keys.at(-1), ['keyup', 'x']);
  assert.ok(!h.context._shieldEngaged);
  const n = h.keys.length;
  h.context._resetTouchGestures();
  assert.equal(h.keys.length, n);
}
for (const reset of ['touchcancel', 'pagehide', 'visibilitychange']) {
  const h = harness(); h.context._secondaryKind = 5;
  h.button('touch-mine', 'touchstart', 1); h.context.setShieldEngaged(true);
  if (reset === 'touchcancel') h.button('touch-mine', reset, 1);
  else {
    h.button('touch-mine', 'touchend', 1);
    if (reset === 'pagehide') h.context.window.handlers.pagehide();
    else { h.context.document.hidden = true; h.context.document.handlers.visibilitychange(); }
  }
  assert.deepEqual(h.keys, [['keydown', 'x'], ['keyup', 'x']]);
  h.button('touch-mine', 'touchend', 1); // stale release
  assert.equal(h.keys.length, 2);
}
// The two-hand Shield button still holds only until release.
{
  const h = harness(); h.context._oneHand = false; h.context._secondaryKind = 5;
  h.button('touch-mine', 'touchstart', 1);
  h.button('touch-mine', 'touchend', 1);
  assert.deepEqual(h.keys, [['keydown', 'x'], ['keyup', 'x']]);
}
// Reset before the engine has mirrored the new trigger still releases it.
{
  const h = harness(); h.context._secondaryKind = 5;
  h.button('touch-mine', 'touchstart', 1);
  h.button('touch-mine', 'touchend', 1);
  h.context._resetTouchGestures();
  assert.deepEqual(h.keys, [['keydown', 'x'], ['keyup', 'x']]);
}
// A preceding non-shield pulse cannot release a new Shield toggle, and
// the long-press gesture can turn off the button's engaged shield.
{
  const h = harness(); h.context._mineAvailable = true;
  h.context._secondaryKind = 0;
  h.send('touchstart'); h.advance(400); h.send('touchend');
  h.context._secondaryKind = 5;
  h.button('touch-mine', 'touchstart', 2); h.context.setShieldEngaged(true);
  h.button('touch-mine', 'touchend', 2); h.advance(100);
  assert.deepEqual(h.keys, [['keydown', 'x'], ['keydown', 'x']]);
  h.send('touchstart'); h.advance(400); h.context.setShieldEngaged(false);
  h.send('touchend'); h.advance(100);
  assert.deepEqual(h.keys.at(-1), ['keyup', 'x']);
  assert.equal(h.keys.length, 3);
}
// Both one-hand inputs deliberately press to discard an empty held Shield.
for (const gesture of [false, true]) {
  const h = harness(); h.context._secondaryKind = 5;
  h.context._mineAvailable = true;
  h.context.setShieldEngaged(true, true);
  if (gesture) { h.send('touchstart'); h.advance(400); h.send('touchend'); }
  else {
    h.button('touch-mine', 'touchstart', 1);
    h.button('touch-mine', 'touchend', 1);
  }
  assert.deepEqual(h.keys, [['keyup', 'x'], ['keydown', 'x'], ['keyup', 'x']]);
  h.context.setShieldEngaged(false, false); // engine removed the weapon
  h.context._resetTouchGestures();
  assert.deepEqual(h.keys, [['keyup', 'x'], ['keydown', 'x'], ['keyup', 'x']]);
}
// A tutorial prompt's rows are full-width tap bands: while one is open,
// fingers on the joystick zone or a circle button, in either layout, are
// canvas taps (touch_tap) and never steer or press a key.
for (const oneHand of [true, false]) {
  const h = harness(); const taps = [];
  h.context.Module._web_menu_tap = (nx, ny) => taps.push([nx, ny]);
  h.context._oneHand = oneHand; h.context._tapFire = false;
  h.context._promptOpen = true;
  h.send('touchstart', 200, 300, 7); h.advance(30); h.send('touchend', 200, 300, 7);
  assert.deepEqual(taps, [[0.2, 0.5]]);
  const c = h.container.querySelector('.touch-shoot');
  c.handlers.touchstart({ preventDefault() {}, changedTouches:[{ identifier:8, clientX:500, clientY:420 }] });
  c.handlers.touchend({ preventDefault() {}, changedTouches:[{ identifier:8, clientX:500, clientY:420 }] });
  assert.deepEqual(taps[1], [0.5, 0.7]);
  assert.equal(h.keys.length, 0);
}
// A full-screen card over a stopped game (help card, roster, pause):
// the joystick zone forwards its fingers as canvas taps in both layouts,
// so the two-hand help card's INPUT METHOD band (the left half, under
// the zone) answers from the first tap — but the circle buttons keep
// their keys, so the pause button still resumes.
for (const oneHand of [true, false]) {
  const h = harness(); const taps = [];
  h.context.Module._web_menu_tap = (nx, ny) => taps.push([nx, ny]);
  h.context._oneHand = oneHand; h.context._tapFire = false;
  h.context._cardOpen = true;
  h.send('touchstart', 250, 450, 7); h.advance(30); h.send('touchend', 250, 450, 7);
  assert.deepEqual(taps, [[0.25, 0.75]]);
  assert.equal(h.keys.length, 0);
  h.button('touch-pause', 'touchstart', 9); h.button('touch-pause', 'touchend', 9);
  assert.deepEqual(h.keys, [['keydown', 'p'], ['keyup', 'p']]);
  assert.equal(taps.length, 1);
}
// A controller disconnect pauses an open tutorial question. GLGame's
// tutorial_prompt_active() bridge relinquishes prompt ownership while
// paused, then restores it after the play button resumes the question.
for (const oneHand of [true, false]) {
  const h = harness(); const taps = [];
  h.context._oneHand = oneHand; h.context._tapFire = false;
  h.context.Module._web_menu_tap = (nx, ny) => taps.push([nx, ny]);
  const btn = h.container.querySelector('.touch-pause');
  const e = { preventDefault() {},
    changedTouches:[{ identifier:42, clientX:875, clientY:72 }] };
  const tap = () => { btn.handlers.touchstart(e); btn.handlers.touchend(e); };
  h.context._promptOpen = true;
  tap();
  assert.equal(h.keys.length, 0);
  assert.deepEqual(taps, [[0.875, 0.12]]);
  h.context._promptOpen = false; h.context._cardOpen = true;
  tap();
  assert.deepEqual(h.keys, [['keydown', 'p'], ['keyup', 'p']]);
  assert.equal(taps.length, 1);
  h.context._promptOpen = true; h.context._cardOpen = false;
  tap();
  assert.equal(h.keys.length, 2);
  assert.deepEqual(taps[1], [0.875, 0.12]);
}
// The pause button is built showing the play triangle while the game is
// stopped (setCardOpen toggles it live; the class is set at build too,
// since a layout switch on the help card rebuilds the controls).
{
  const h = harness(); h.context._cardOpen = true;
  h.container.children.length = 0; h.context.buildTouchControls();
  assert.ok(h.container.querySelector('.touch-pause').classList.contains('paused'));
  const g = harness();
  assert.ok(!g.container.querySelector('.touch-pause').classList.contains('paused'));
}
// Two-hand live play is unchanged: the stick steers and forwards nothing.
{
  const h = harness(); const taps = [];
  h.context.Module._web_menu_tap = (nx, ny) => taps.push([nx, ny]);
  h.context._oneHand = false; h.context._tapFire = false;
  h.send('touchstart', 250, 450, 7); h.advance(30); h.send('touchend', 250, 450, 7);
  assert.equal(taps.length, 0);
}
// A thumb still steering when the pause screen opens is not a tap on its
// rows when it lifts; the next finger is, and so is a finger in live play.
{
  const h = harness(); const taps = [];
  h.context.Module._web_menu_tap = (nx, ny) => taps.push([nx, ny]);
  h.send('touchstart', 500, 480, 7); h.advance(30);
  h.context._cardOpen = true; h.context._cardSeq++;
  h.context._tapFire = false; h.context._holdRelease();
  h.send('touchend', 500, 480, 7);
  assert.equal(taps.length, 0);
  h.send('touchstart', 500, 480, 7); h.send('touchend', 500, 480, 7);
  assert.deepEqual(taps, [[0.5, 0.8]]);
  h.context._cardOpen = false;
  h.send('touchstart', 500, 480, 7); h.send('touchend', 500, 480, 7);
  assert.equal(taps.length, 2);
}
// The setCardOpen bridge itself: under a card only the pause button shows,
// on one it cannot resume (help card, roster, game over) not even that, and each opening counts once.
{
  const start = source.indexOf('let _cardOpen = false;');
  const end = source.indexOf('let _secondaryKind', start);
  const visStart = source.indexOf('function applyCircleButtonVisibility()');
  const visEnd = source.indexOf('function setMenuMode(', visStart);
  assert.ok(start >= 0 && end > start && visStart >= 0 && visEnd > visStart);
  const button = cls => ({ style: {}, classList: { contains: name => name === cls } });
  const pause = button('touch-pause'), boost = button('touch-boost'), stick = { style: {} };
  let placed = 0;
  const context = { window: {}, document: { querySelector: () => null },
    _circleButtonEls: [pause, boost], _joyPlaceholderEls: [stick],
    _positionJoyPlaceholder: () => placed++,
    _inMenuMode: false, _oneHand: true, _mineAvailable: true };
  vm.createContext(context);
  vm.runInContext(source.slice(start, end) + source.slice(visStart, visEnd) +
                  '\nglobalThis.seq = () => _cardSeq;', context);
  const shown = () => [pause, boost, stick].map(el => el.style.display !== 'none');
  context.window.setCardOpen(1);
  assert.deepEqual(shown(), [true, false, false]);
  context.window.setCardOpen(1); assert.equal(context.seq(), 1);
  context.window.setCardOpen(0);
  assert.deepEqual(shown(), [true, true, true]); assert.equal(placed, 1);
  context.window.setCardOpen(2);
  assert.deepEqual(shown(), [false, false, false]); assert.equal(context.seq(), 2);
  // CONTROLS opens the help card over the pause screen and closes back to it.
  context.window.setCardOpen(1);
  assert.deepEqual(shown(), [true, false, false]); assert.equal(context.seq(), 2);
}
console.log('touch_one_hand_web: all checks passed');

// The fire-hold takeover stays a gameplay keydown but is marked as an
// analytics continuation of the preceding tap, even after its keyup fired.
for (const gap of [50, 100]) {
  const h = harness(); steer(h); h.send('touchend'); h.advance(100);
  h.send('touchstart',500,400-.4*r); h.advance(20); h.send('touchend');
  h.advance(gap); h.send('touchstart',500,400-.4*r);
  const downs = h.keyEvents.filter(e => e.type === 'keydown' && e.key === ' ');
  assert.equal(downs.length,2);
  assert.equal(downs[0].newtoniaControlContinuation,false);
  assert.equal(downs[1].newtoniaControlContinuation,true);
}
console.log('touch analytics continuation checks passed');
