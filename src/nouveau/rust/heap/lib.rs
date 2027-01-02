// SPDX-License-Identifier: MIT

//! Memory for one compilation.
//!
//! NAK makes tens of thousands of small allocations for a shader, and all but
//! the result are gone when it is done. The heap of the process has to manage
//! each of them as if it might live forever, and to share it with all other
//! threads. On Windows each one is a call of HeapAlloc() and one of HeapFree().
//!
//! Between [`Scope::enter`] and the end of the [`Scope`] what the thread
//! allocates comes from a few blocks of its own instead. Freed memory waits in
//! a list for the next allocation of its size, and when the scope ends all of
//! it goes at once.
//!
//! What has to live longer is to be allocated in [`Scope::outside`]. If
//! something else is left when a scope ends, its memory stays where it is for
//! good. So nothing goes wrong with it, but the memory is lost: [`kept`] tells
//! how often that happened. Until the end no other thread may free or resize
//! it, which is what makes [`Scope::enter`] unsafe.
//!
//! This is the global allocator of every static library which has this crate in
//! it. When several of those end up in one binary the linker takes the
//! allocator of any one of them for all, so they all have to use this crate.

use std::alloc::{GlobalAlloc, Layout, System};
use std::cell::Cell;
use std::mem::{align_of, size_of};
use std::ptr::{copy_nonoverlapping, null_mut, write_bytes};
use std::sync::atomic::{AtomicPtr, AtomicUsize, Ordering};

/// What all memory from a pool is aligned to.
const ALIGN: usize = 16;
/// The largest allocation which comes from a pool.
const LARGEST: usize = 256 << 10;
/// Sizes up to here have a list for every 16 bytes, larger ones four for every
/// power of two.
const FINE: usize = 1 << 10;
const CLASSES: usize = class_of(LARGEST) + 1;

/// The first block of the first pool.
const FIRST_BLOCK: usize = 64 << 10;
/// How much stays allocated from one compilation to the next.
const MOST_SPARE: usize = 1 << 20;
/// Each block is as large as all before it together, so there can't be more.
const BLOCKS: usize = 16;

const fn class_of(size: usize) -> usize {
    if size <= FINE {
        size.div_ceil(ALIGN)
    } else {
        let last = size - 1;
        let top = last.ilog2();
        let above = (top - FINE.ilog2()) as usize;
        FINE / ALIGN + 1 + above * 4 + ((last >> (top - 2)) & 3)
    }
}

const fn size_of_class(class: usize) -> usize {
    if class <= FINE / ALIGN {
        class * ALIGN
    } else {
        let above = class - (FINE / ALIGN + 1);
        (5 + above % 4) << (FINE.ilog2() as usize - 2 + above / 4)
    }
}

struct Free {
    next: *mut Free,
}

#[derive(Clone, Copy)]
struct Block {
    start: *mut u8,
    bytes: usize,
}

impl Block {
    fn new(bytes: usize) -> Option<Block> {
        #[cfg(test)]
        if tests::NO_MORE_BLOCKS.load(Ordering::Relaxed) {
            return None;
        }
        // Twice as much as before may be more than there can be at all.
        let layout = Layout::from_size_align(bytes, ALIGN).ok()?;
        let start = unsafe { System.alloc(layout) };
        if start.is_null() {
            return None;
        }
        #[cfg(test)]
        tests::BLOCKS_IN_USE.fetch_add(1, Ordering::Relaxed);
        Some(Block { start, bytes })
    }

    unsafe fn free(self) {
        unsafe {
            // new() has made the same one.
            let layout = Layout::from_size_align_unchecked(self.bytes, ALIGN);
            System.dealloc(self.start, layout);
        }
        #[cfg(test)]
        tests::BLOCKS_IN_USE.fetch_sub(1, Ordering::Relaxed);
    }
}

/// It lies at the start of its first block.
struct Pool {
    /// What is left of the newest block.
    at: *mut u8,
    left: usize,
    /// How many allocations have not been freed yet.
    live: usize,
    free: [*mut Free; CLASSES],
    blocks: [Block; BLOCKS],
    block_count: usize,
    /// The next one in KEPT.
    next: *mut Pool,
}

const _: () = assert!(size_of::<Pool>() <= FIRST_BLOCK / 16);
const _: () = assert!(align_of::<Pool>() <= ALIGN);

impl Pool {
    fn new() -> *mut Pool {
        let spare = SPARE.swap(null_mut(), Ordering::Acquire);
        if !spare.is_null() {
            return spare;
        }

        match Block::new(FIRST_SIZE.load(Ordering::Relaxed)) {
            Some(block) => unsafe { Pool::start(block) },
            None => null_mut(),
        }
    }

    /// Makes `block` a pool from which nothing has been allocated.
    unsafe fn start(block: Block) -> *mut Pool {
        const SIZE: usize = size_of::<Pool>().next_multiple_of(ALIGN);
        const NONE: Block = Block {
            start: null_mut(),
            bytes: 0,
        };
        let mut blocks = [NONE; BLOCKS];
        blocks[0] = block;
        let pool = block.start.cast::<Pool>();
        unsafe {
            pool.write(Pool {
                at: block.start.add(SIZE),
                left: block.bytes - SIZE,
                live: 0,
                free: [null_mut(); CLASSES],
                blocks,
                block_count: 1,
                next: null_mut(),
            });
        }
        pool
    }

    #[inline]
    fn alloc(&mut self, class: usize) -> *mut u8 {
        let free = self.free[class];
        if !free.is_null() {
            self.free[class] = unsafe { (*free).next };
            self.live += 1;
            return free.cast();
        }
        let bytes = size_of_class(class);
        if bytes > self.left && !self.add_block(bytes) {
            return null_mut();
        }
        let start = self.at;
        self.at = unsafe { start.add(bytes) };
        self.left -= bytes;
        self.live += 1;
        start
    }

    #[cold]
    #[inline(never)]
    fn add_block(&mut self, least: usize) -> bool {
        if self.block_count == BLOCKS {
            return false;
        }
        let bytes = self.bytes().max(least.next_power_of_two());
        let Some(block) = Block::new(bytes) else {
            return false;
        };
        self.blocks[self.block_count] = block;
        self.block_count += 1;
        self.at = block.start;
        self.left = bytes;
        true
    }

    fn bytes(&self) -> usize {
        self.blocks[..self.block_count]
            .iter()
            .fold(0, |sum, b| sum.saturating_add(b.bytes))
    }

    /// Whether this is memory which alloc() has given out.
    #[inline]
    fn owns(&self, ptr: *mut u8) -> bool {
        // Most of it is in the last ones.
        self.blocks[..self.block_count]
            .iter()
            .rev()
            .any(|b| (ptr as usize).wrapping_sub(b.start as usize) < b.bytes)
    }

    #[inline]
    fn dealloc(&mut self, ptr: *mut u8, class: usize) {
        let free: *mut Free = ptr.cast();
        unsafe {
            free.write(Free {
                next: self.free[class],
            });
        }
        self.free[class] = free;
        self.live -= 1;
    }

    /// Makes what has been allocated last larger or smaller where it is.
    #[inline]
    fn resize_last(&mut self, ptr: *mut u8, from: usize, to: usize) -> bool {
        let (old, new) = (size_of_class(from), size_of_class(to));
        if ptr.wrapping_add(old) != self.at || new > self.left + old {
            return false;
        }
        self.at = ptr.wrapping_add(new);
        self.left = self.left + old - new;
        true
    }

    /// The scope is over.
    unsafe fn end(pool: *mut Pool) {
        let this = unsafe { &mut *pool };
        if this.live != 0 {
            let mut first = KEPT.load(Ordering::Relaxed);
            loop {
                this.next = first;
                match KEPT.compare_exchange_weak(
                    first,
                    pool,
                    Ordering::Release,
                    Ordering::Relaxed,
                ) {
                    Ok(_) => return,
                    Err(now) => first = now,
                }
            }
        }

        // The next one shall get by with a single block.
        let bytes = this.bytes();
        if this.block_count == 1 {
            unsafe { Pool::start(this.blocks[0]) };
            if SPARE
                .compare_exchange(
                    null_mut(),
                    pool,
                    Ordering::Release,
                    Ordering::Relaxed,
                )
                .is_ok()
            {
                return;
            }
        } else if bytes <= MOST_SPARE {
            FIRST_SIZE.fetch_max(bytes, Ordering::Relaxed);
        }
        unsafe { Pool::release(pool) };
    }

    unsafe fn release(pool: *mut Pool) {
        let (blocks, count) = unsafe { ((*pool).blocks, (*pool).block_count) };
        for block in &blocks[..count] {
            unsafe { block.free() };
        }
    }
}

thread_local! {
    /// The pool of this thread, plus PAUSED if it is not to allocate from it
    /// now. As long as this needs neither an initializer nor a destructor the
    /// target puts it into the thread's own segment, and looking at it does
    /// not allocate.
    static CURRENT: Cell<*mut Pool> = const { Cell::new(null_mut()) };
}

/// What belongs to the pool is still given back to it. Pools are aligned to
/// more than this.
const PAUSED: usize = 1;
const _: () = assert!(PAUSED < ALIGN);

#[inline]
fn is_paused(pool: *mut Pool) -> bool {
    pool as usize & PAUSED != 0
}

#[inline]
fn without_pause(pool: *mut Pool) -> *mut Pool {
    pool.cast::<u8>()
        .wrapping_sub(pool as usize & PAUSED)
        .cast()
}

/// Older versions of Rust have no such segment for windows-gnu. The allocator
/// must not look at CURRENT then, and there are no pools.
const NO_SEGMENT: bool =
    cfg!(all(windows, target_env = "gnu", not(target_abi = "llvm")));

/// Where new memory for this thread comes from.
#[inline]
fn current() -> *mut Pool {
    if NO_SEGMENT || is_paused(CURRENT.get()) {
        null_mut()
    } else {
        CURRENT.get()
    }
}

/// What the memory which it frees may belong to.
#[inline]
fn owner() -> *mut Pool {
    if NO_SEGMENT {
        null_mut()
    } else {
        without_pause(CURRENT.get())
    }
}

/// A pool without allocations, for the next scope.
static SPARE: AtomicPtr<Pool> = AtomicPtr::new(null_mut());
/// How large its block is if there is none.
static FIRST_SIZE: AtomicUsize = AtomicUsize::new(FIRST_BLOCK);
/// Pools whose scopes have ended before all of their allocations were freed.
static KEPT: AtomicPtr<Pool> = AtomicPtr::new(null_mut());

#[cold]
#[inline(never)]
fn find_kept(first: *mut Pool, ptr: *mut u8) -> bool {
    let mut pool = first;
    while let Some(this) = unsafe { pool.as_ref() } {
        if this.owns(ptr) {
            return true;
        }
        pool = this.next;
    }
    false
}

/// Whether this belongs to a pool whose scope is over.
#[inline]
fn is_kept(ptr: *mut u8) -> bool {
    let first = KEPT.load(Ordering::Acquire);
    !first.is_null() && find_kept(first, ptr)
}

/// How many scopes have ended before all of their allocations were freed.
pub fn kept() -> usize {
    let mut count = 0;
    let mut pool = KEPT.load(Ordering::Acquire);
    while let Some(this) = unsafe { pool.as_ref() } {
        count += 1;
        pool = this.next;
    }
    count
}

/// Gives back what would wait for the next scope.
pub fn trim() {
    let spare = SPARE.swap(null_mut(), Ordering::Acquire);
    if !spare.is_null() {
        unsafe { Pool::release(spare) };
    }
}

pub struct Scope {
    /// Null inside of another scope, to which everything then belongs.
    pool: *mut Pool,
}

impl Scope {
    /// # Safety
    ///
    /// As long as the scope is there, no other thread may free or resize
    /// anything that has been allocated in it. That thread would take it for
    /// memory of the process's heap.
    pub unsafe fn enter() -> Scope {
        if NO_SEGMENT || !CURRENT.get().is_null() {
            return Scope { pool: null_mut() };
        }
        let pool = Pool::new();
        CURRENT.set(pool);
        Scope { pool }
    }

    /// Whatever `f` allocates may outlive the scope, and so may what it makes
    /// larger or smaller. What belongs to the scope can be freed there, too.
    pub fn outside<T>(&self, f: impl FnOnce() -> T) -> T {
        struct Resume;
        impl Drop for Resume {
            fn drop(&mut self) {
                // `f` may have ended the scope around this one, and may even
                // have begun another.
                CURRENT.set(without_pause(CURRENT.get()));
            }
        }
        if NO_SEGMENT || current().is_null() {
            return f();
        }
        CURRENT.set(current().cast::<u8>().wrapping_add(PAUSED).cast());
        let _resume = Resume;
        f()
    }
}

impl Drop for Scope {
    fn drop(&mut self) {
        if !self.pool.is_null() {
            CURRENT.set(null_mut());
            unsafe { Pool::end(self.pool) };
        }
    }
}

struct Heap;

#[global_allocator]
static HEAP: Heap = Heap;

/// Never in a pool.
#[inline]
fn is_special(layout: Layout) -> bool {
    layout.align() > ALIGN || layout.size() > LARGEST
}

unsafe impl GlobalAlloc for Heap {
    #[inline]
    unsafe fn alloc(&self, layout: Layout) -> *mut u8 {
        if !is_special(layout) {
            if let Some(pool) = unsafe { current().as_mut() } {
                let ptr = pool.alloc(class_of(layout.size()));
                if !ptr.is_null() {
                    return ptr;
                }
            }
        }
        unsafe { System.alloc(layout) }
    }

    #[inline]
    unsafe fn dealloc(&self, ptr: *mut u8, layout: Layout) {
        if !is_special(layout) {
            if let Some(pool) = unsafe { owner().as_mut() } {
                if pool.owns(ptr) {
                    return pool.dealloc(ptr, class_of(layout.size()));
                }
            }
            if is_kept(ptr) {
                return;
            }
        }
        unsafe { System.dealloc(ptr, layout) }
    }

    #[inline]
    unsafe fn alloc_zeroed(&self, layout: Layout) -> *mut u8 {
        if is_special(layout) || current().is_null() {
            return unsafe { System.alloc_zeroed(layout) };
        }
        unsafe {
            let ptr = self.alloc(layout);
            if !ptr.is_null() {
                write_bytes(ptr, 0, layout.size());
            }
            ptr
        }
    }

    #[inline]
    unsafe fn realloc(
        &self,
        ptr: *mut u8,
        layout: Layout,
        new_size: usize,
    ) -> *mut u8 {
        // What the process's heap has stays there.
        let mut pool = unsafe { owner().as_mut() };
        if let Some(pool_ref) = &pool {
            if is_special(layout) || !pool_ref.owns(ptr) {
                pool = None;
            }
        }
        if pool.is_none() && (is_special(layout) || !is_kept(ptr)) {
            return unsafe { System.realloc(ptr, layout, new_size) };
        }

        let new = unsafe {
            Layout::from_size_align_unchecked(new_size, layout.align())
        };
        if let Some(pool) = pool {
            // Outside of the scope it has to leave the pool.
            if !is_special(new) && !current().is_null() {
                let (from, to) = (class_of(layout.size()), class_of(new_size));
                if from == to || pool.resize_last(ptr, from, to) {
                    return ptr;
                }
            }
        }
        unsafe {
            let to = self.alloc(new);
            if !to.is_null() {
                copy_nonoverlapping(ptr, to, layout.size().min(new_size));
                self.dealloc(ptr, layout);
            }
            to
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::panic::catch_unwind;
    use std::sync::atomic::AtomicBool;
    use std::sync::{Barrier, Mutex, MutexGuard};
    use std::time::{Duration, Instant};

    /// What the pools have from the process's heap, and whether it has more.
    pub(super) static BLOCKS_IN_USE: AtomicUsize = AtomicUsize::new(0);
    pub(super) static NO_MORE_BLOCKS: AtomicBool = AtomicBool::new(false);

    fn blocks_in_use() -> usize {
        BLOCKS_IN_USE.load(Ordering::Relaxed)
    }

    /// One test after the other, each from the beginning: they count what is
    /// there. None if this target has no pools at all.
    fn alone() -> Option<MutexGuard<'static, ()>> {
        static ALONE: Mutex<()> = Mutex::new(());
        if NO_SEGMENT {
            return None;
        }
        let guard = ALONE.lock().unwrap_or_else(|e| e.into_inner());
        trim();
        FIRST_SIZE.store(FIRST_BLOCK, Ordering::Relaxed);
        // One which has failed may have left that.
        NO_MORE_BLOCKS.store(false, Ordering::Relaxed);
        Some(guard)
    }

    /// No test gives other threads anything before the scope is over.
    fn enter() -> Scope {
        unsafe { Scope::enter() }
    }

    struct Random(u32);

    impl Random {
        fn next(&mut self, n: usize) -> usize {
            self.0 = self.0.wrapping_mul(1664525).wrapping_add(1013904223);
            (self.0 >> 8) as usize % n
        }

        /// Mostly small ones, as compilers want them.
        fn size(&mut self) -> usize {
            let most = 1
                << if self.next(100) == 0 {
                    self.next(20)
                } else {
                    self.next(13)
                };
            1 + self.next(most)
        }
    }

    fn in_pool(ptr: *mut u8) -> bool {
        unsafe { owner().as_ref() }.is_some_and(|p| p.owns(ptr))
    }

    fn live() -> usize {
        unsafe { owner().as_ref() }.unwrap().live
    }

    #[test]
    fn classes() {
        let mut before = 0;
        for size in 1..=LARGEST {
            let class = class_of(size);
            assert!(class == before || class == before + 1);
            assert!(class < CLASSES);
            assert!(size_of_class(class) >= size);
            assert!(class == 0 || size_of_class(class - 1) < size);
            assert!(size_of_class(class) % ALIGN == 0);
            assert!(size <= FINE || size_of_class(class) - size <= size / 4);
            before = class;
        }
        assert!(before == CLASSES - 1 && size_of_class(before) == LARGEST);
    }

    /// One allocation and what has been written into it.
    struct Item {
        ptr: *mut u8,
        layout: Layout,
        value: u8,
    }

    impl Item {
        fn new(random: &mut Random, value: u8) -> Item {
            let aligns = if random.next(50) == 0 { 8 } else { 5 };
            let align = 1 << random.next(aligns);
            let size = match random.next(400) {
                0 => LARGEST - 1 + random.next(3),
                1 => LARGEST + random.size(),
                _ => random.size(),
            };
            let layout = Layout::from_size_align(size, align).unwrap();
            let zeroed = random.next(4) == 0;
            let ptr = unsafe {
                if zeroed {
                    HEAP.alloc_zeroed(layout)
                } else {
                    HEAP.alloc(layout)
                }
            };
            assert!(!ptr.is_null() && ptr as usize % align == 0);
            assert!(
                in_pool(ptr) == !(is_special(layout) || current().is_null())
            );
            let mut item = Item { ptr, layout, value };
            if zeroed {
                item.check(0);
            }
            item.write(0);
            item
        }

        fn bytes(&mut self) -> &mut [u8] {
            unsafe {
                std::slice::from_raw_parts_mut(self.ptr, self.layout.size())
            }
        }

        fn write(&mut self, from: usize) {
            let value = self.value;
            self.bytes()[from..].fill(value);
        }

        fn check(&mut self, value: u8) {
            assert!(self.bytes().iter().all(|b| *b == value));
        }

        fn resize(&mut self, size: usize) {
            let old = self.layout.size();
            let was_in_pool = in_pool(self.ptr);
            self.ptr = unsafe { HEAP.realloc(self.ptr, self.layout, size) };
            assert!(!self.ptr.is_null());
            assert!(self.ptr as usize % self.layout.align() == 0);
            self.layout =
                Layout::from_size_align(size, self.layout.align()).unwrap();
            assert!(
                in_pool(self.ptr)
                    == (was_in_pool
                        && !is_special(self.layout)
                        && !current().is_null())
            );
            let value = self.value;
            assert!(self.bytes()[..old.min(size)].iter().all(|b| *b == value));
            self.write(old.min(size));
        }

        fn free(mut self) {
            self.check(self.value);
            unsafe { HEAP.dealloc(self.ptr, self.layout) };
        }
    }

    fn work(seed: u32) {
        let mut random = Random(seed);
        let mut outside: Vec<Item> = Vec::new();
        for i in 0..20 {
            outside.push(Item::new(&mut random, i));
        }
        for round in 0..20 {
            let scope = enter();
            let mut items: Vec<Item> = Vec::new();
            let most = 1 + random.next(300);
            for i in 0..2000 {
                match random.next(5) {
                    0 | 1 if items.len() < most => {
                        items.push(Item::new(&mut random, i as u8));
                    }
                    2 if !items.is_empty() => {
                        let item = items.swap_remove(random.next(items.len()));
                        if random.next(8) == 0 {
                            scope.outside(|| item.free());
                        } else {
                            item.free();
                        }
                    }
                    3 if !items.is_empty() => {
                        let at = random.next(items.len());
                        let size = items[at].layout.size();
                        let size = match random.next(4) {
                            0 => random.size(),
                            1 => size.div_ceil(2),
                            _ => size * 2,
                        };
                        if random.next(8) == 0 {
                            scope.outside(|| items[at].resize(size));
                        } else {
                            items[at].resize(size);
                        }
                    }
                    4 if random.next(10) == 0 => {
                        // The scope may well free or resize what is older.
                        let at = random.next(outside.len());
                        let size = random.size();
                        outside[at].resize(size);
                        outside.swap_remove(at).free();
                        let new =
                            scope.outside(|| Item::new(&mut random, i as u8));
                        assert!(!in_pool(new.ptr));
                        scope.outside(|| outside.push(new));
                    }
                    _ => {}
                }
            }
            let pooled = items.iter().filter(|i| in_pool(i.ptr)).count();
            // The list of items itself is one more, unless it is empty.
            assert!(live() == pooled + (items.capacity() != 0) as usize);
            for item in items {
                item.free();
            }
            drop(scope);
            assert!(CURRENT.get().is_null(), "round {round}");
        }
        for item in outside {
            item.free();
        }
    }

    #[test]
    fn random_use() {
        let Some(_alone) = alone() else { return };
        let before = (kept(), blocks_in_use());
        for seed in 1..30 {
            work(seed);
        }
        let threads: Vec<_> = (100..104)
            .map(|seed| std::thread::spawn(move || work(seed)))
            .collect();
        for thread in threads {
            thread.join().unwrap();
        }
        trim();
        assert!(SPARE.load(Ordering::Relaxed).is_null());
        assert!((kept(), blocks_in_use()) == before);
    }

    /// Two threads take turns with the same pool. Nothing but the pool itself
    /// tells one of them that the other has finished with the memory, so that
    /// ThreadSanitizer sees if that is not enough.
    #[test]
    fn a_pool_goes_from_thread_to_thread() {
        /// The turn of nobody: one of them has failed, so the other leaves.
        const OVER: usize = usize::MAX;
        struct Failure<'a>(&'a AtomicUsize);
        impl Drop for Failure<'_> {
            fn drop(&mut self) {
                if std::thread::panicking() {
                    self.0.store(OVER, Ordering::Relaxed);
                }
            }
        }
        let Some(_alone) = alone() else { return };
        trim();
        let before = blocks_in_use();
        drop(enter());
        let (turn, pool) = (AtomicUsize::new(0), SPARE.load(Ordering::Relaxed));
        assert!(!pool.is_null());
        // A thread may see that it is its turn before it sees that the pool is
        // back. It is not to get another one then, but to look again.
        NO_MORE_BLOCKS.store(true, Ordering::Relaxed);
        std::thread::scope(|threads| {
            for own in 0..2 {
                let (turn, pool) = (&turn, pool as usize);
                threads.spawn(move || {
                    let _failure = Failure(turn);
                    for round in (own..1000).step_by(2) {
                        let begin = Instant::now();
                        let scope = loop {
                            let now = turn.load(Ordering::Relaxed);
                            if now == OVER {
                                return;
                            }
                            if now == round {
                                let scope = enter();
                                if !scope.pool.is_null() {
                                    break scope;
                                }
                            }
                            assert!(begin.elapsed() < Duration::from_secs(60));
                            std::thread::yield_now();
                        };
                        assert!(CURRENT.get() as usize == pool);
                        let mut list: Vec<usize> = Vec::new();
                        for i in 0..100 {
                            list.push(round + i);
                        }
                        assert!(in_pool(list.as_mut_ptr().cast()));
                        assert!(
                            list.iter().sum::<usize>() == 100 * round + 4950
                        );
                        drop(list);
                        drop(scope);
                        // Unless it is OVER.
                        turn.fetch_max(round + 1, Ordering::Relaxed);
                    }
                });
            }
        });
        NO_MORE_BLOCKS.store(false, Ordering::Relaxed);
        trim();
        assert!(blocks_in_use() == before);
    }

    #[test]
    fn blocks_are_used_to_the_end() {
        let Some(_alone) = alone() else { return };
        let mut items = Vec::with_capacity(4 * FIRST_BLOCK / ALIGN);
        let _scope = enter();
        let pool = || unsafe { CURRENT.get().as_ref() }.unwrap();
        let layout = Layout::from_size_align(ALIGN, ALIGN).unwrap();
        for count in 1..4 {
            loop {
                let ptr = unsafe { HEAP.alloc(layout) };
                items.push(ptr);
                assert!(pool().block_count == count);
                let block = pool().blocks[count - 1];
                let end = ptr as usize - block.start as usize + ALIGN;
                assert!(end <= block.bytes && in_pool(ptr));
                if end == block.bytes {
                    break;
                }
            }
            assert!(pool().left == 0);
        }
        let blocks = &pool().blocks[..3];
        for block in blocks {
            let end = block.start.wrapping_add(block.bytes);
            assert!(in_pool(end) == blocks.iter().any(|b| b.start == end));
        }
        for ptr in &items {
            unsafe { HEAP.dealloc(*ptr, layout) };
        }
    }

    #[test]
    fn everything_is_given_back() {
        let Some(_alone) = alone() else { return };
        let before = blocks_in_use();
        // Of two pools at the same time one waits for the next scope.
        let both = Barrier::new(2);
        std::thread::scope(|threads| {
            for _ in 0..2 {
                threads.spawn(|| {
                    let _scope = enter();
                    drop(vec![1u8; 100]);
                    both.wait();
                });
            }
        });
        assert!(blocks_in_use() == before + 1);
        trim();
        assert!(blocks_in_use() == before);
        // One which has got several blocks does not.
        {
            let _scope = enter();
            drop((0..100).map(|i| vec![i; 50000]).collect::<Vec<Vec<u8>>>());
            assert!(blocks_in_use() > before + 2);
        }
        assert!(blocks_in_use() == before);
    }

    #[test]
    fn goes_on_without_memory() {
        let Some(_alone) = alone() else { return };
        let before = (kept(), blocks_in_use());
        // No layout may be as large as this.
        for bytes in [usize::MAX, 1 << (usize::BITS - 1), isize::MAX as usize] {
            assert!(Block::new(bytes).is_none());
        }
        // Nobody has all of the address space.
        let large = 1 << (usize::BITS - 2);
        let blocks: Vec<_> = (0..4).map_while(|_| Block::new(large)).collect();
        assert!(std::hint::black_box(&blocks).len() < 4);
        for block in blocks {
            unsafe { block.free() };
        }
        NO_MORE_BLOCKS.store(true, Ordering::Relaxed);
        {
            let scope = enter();
            assert!(CURRENT.get().is_null());
            let list = vec![1u8; 1000];
            assert!(scope.outside(|| list.len()) == 1000);
        }
        NO_MORE_BLOCKS.store(false, Ordering::Relaxed);
        {
            let _scope = enter();
            NO_MORE_BLOCKS.store(true, Ordering::Relaxed);
            let mut lists: Vec<_> = (0..100).map(|i| vec![i; 2000]).collect();
            let pooled = |list: &&Vec<u8>| in_pool(list.as_ptr() as *mut u8);
            let count = lists.iter().filter(pooled).count();
            assert!(count > 0 && count < lists.len());
            for (i, list) in lists.iter_mut().enumerate() {
                list.resize(4000, i as u8);
                assert!(list.iter().all(|b| *b == i as u8));
            }
        }
        NO_MORE_BLOCKS.store(false, Ordering::Relaxed);
        trim();
        assert!((kept(), blocks_in_use()) == before);
    }

    #[test]
    fn memory_is_used_again() {
        let Some(_alone) = alone() else { return };
        let _scope = enter();
        let layout = |bytes| Layout::from_size_align(bytes, 4).unwrap();
        unsafe {
            let first = HEAP.alloc(layout(32));
            let other = HEAP.alloc(layout(32));
            assert!(first != other);
            HEAP.dealloc(first, layout(32));
            HEAP.dealloc(other, layout(32));
            assert!(HEAP.alloc(layout(20)) == other);
            assert!(HEAP.alloc(layout(32)) == first);
            HEAP.dealloc(first, layout(32));
            HEAP.dealloc(other, layout(20));
        }
        // The last allocation grows where it is.
        let mut list: Vec<u8> = Vec::with_capacity(100);
        let start = list.as_ptr();
        while list.len() < 3000 {
            list.push(list.len() as u8);
        }
        assert!(list.as_ptr() == start);
        assert!((0..3000).all(|i| list[i] == i as u8));
        // What needs a block of its own size gets one.
        let large = vec![3u8; LARGEST];
        assert!(in_pool(large.as_ptr() as *mut u8));
        let larger = vec![4u8; LARGEST + 1];
        assert!(!in_pool(larger.as_ptr() as *mut u8));
    }

    #[test]
    fn next_scope_needs_one_block() {
        let Some(_alone) = alone() else { return };
        let pool = || unsafe { CURRENT.get().as_ref() }.unwrap();
        let fill = |n| (0..n).map(|i| vec![i as u8; 5000]).collect::<Vec<_>>();
        // Very much memory is not kept, however.
        for items in [100, 1000] {
            let _scope = enter();
            drop(fill(items));
            assert!(pool().block_count > 1);
        }
        let mut unused = 0;
        for round in 0..3 {
            let _scope = enter();
            assert!(pool().bytes() <= MOST_SPARE);
            assert!(round == 0 || pool().left == unused);
            unused = pool().left;
            let items = fill(100);
            assert!(pool().block_count == 1 && items[99][4999] == 99);
        }
    }

    #[test]
    fn inner_scopes_belong_to_the_outer_one() {
        let Some(_alone) = alone() else { return };
        let before = kept();
        let outer = enter();
        let pool = CURRENT.get();
        let text = {
            let inner = enter();
            assert!(CURRENT.get() == pool);
            let text = String::from("made in the inner scope");
            let owned = inner.outside(|| text.clone());
            assert!(!in_pool(owned.as_ptr() as *mut u8));
            text
        };
        assert!(CURRENT.get() == pool && in_pool(text.as_ptr() as *mut u8));
        drop(text);
        drop(outer);
        assert!(CURRENT.get().is_null() && kept() == before);
    }

    #[test]
    fn outside_the_memory_of_the_scope_can_go() {
        let Some(_alone) = alone() else { return };
        let before = (kept(), blocks_in_use());
        let of = |list: &Vec<u8>| in_pool(list.as_ptr() as *mut u8);
        {
            let scope = enter();
            let freed = vec![1u8; 64];
            let mut lists = vec![vec![2u8; 64]; 3];
            assert!(of(&freed) && lists.iter().all(of) && live() == 5);
            scope.outside(|| drop(freed));
            assert!(live() == 4);
            // Larger, smaller, and as it is: all leave the pool if they are
            // touched, and not only if they no longer fit.
            scope.outside(|| {
                lists[0].extend_from_slice(&[2; 200]);
                lists[1].truncate(5);
                lists[1].shrink_to_fit();
                lists[2].reserve_exact(1);
            });
            assert!(!lists.iter().any(of) && live() == 1);
            assert!(lists.iter().flatten().all(|v| *v == 2));
            assert!(lists.iter().flatten().count() == 264 + 5 + 64);
            // Which stays so in the scope.
            lists[1].extend_from_slice(&[2; 300]);
            assert!(!of(&lists[1]) && of(&vec![3u8; 64]));
        }
        trim();
        assert!((kept(), blocks_in_use()) == before);
    }

    #[test]
    fn a_scope_can_end_outside_of_an_inner_one() {
        let Some(_alone) = alone() else { return };
        let before = (kept(), blocks_in_use());
        for another in [false, true] {
            let outer = enter();
            let inner = enter();
            let text = String::from("made in the outer scope");
            let next = inner.outside(|| {
                drop(text);
                drop(outer); // Its memory is gone, or waits for another one.
                trim();
                assert!(CURRENT.get().is_null());
                another.then(enter)
            });
            // What comes now is from the pool of the new one, or from none.
            assert!(CURRENT.get().is_null() != another);
            let item = Box::new(5u64);
            assert!(in_pool(&*item as *const u64 as *mut u8) == another);
            drop(item);
            drop(inner);
            drop(next);
            assert!(CURRENT.get().is_null());
        }
        trim();
        assert!((kept(), blocks_in_use()) == before);
    }

    #[test]
    fn outside_twice_is_outside() {
        let Some(_alone) = alone() else { return };
        let outer = enter();
        let pool = CURRENT.get();
        let inner = enter();
        let pooled = || in_pool(vec![1u8; 10].as_ptr() as *mut u8);
        outer.outside(|| {
            assert!(!pooled());
            inner.outside(|| assert!(!pooled()));
            assert!(!pooled());
            let scope = enter();
            assert!(!pooled() && scope.pool.is_null());
            scope.outside(|| assert!(!pooled()));
            drop(scope);
            assert!(!pooled());
        });
        assert!(pooled() && CURRENT.get() == pool);
    }

    /// Whether there are pools or not. If not, no other test has to wait.
    #[test]
    fn scopes_change_nothing() {
        let _alone = alone();
        let before = kept();
        let outer = enter();
        let inner = enter();
        let mut list = vec![1u8; 100];
        let text = outer.outside(|| {
            list.extend_from_slice(&[1; 100]);
            inner.outside(|| String::from("text"))
        });
        assert!(list.len() == 200 && list.iter().all(|v| *v == 1));
        // The outer one ends first, and the next begins before the inner one
        // is over.
        let next = inner.outside(|| {
            drop(list);
            drop(outer);
            enter()
        });
        let other = vec![2u8; 100];
        drop(inner);
        assert!(other.iter().all(|v| *v == 2));
        drop(other);
        drop(next);
        assert!(text == "text" && kept() == before);
        assert!(!NO_SEGMENT || before == 0);
    }

    #[test]
    fn what_is_left_stays_valid() {
        let Some(_alone) = alone() else { return };
        let before = kept();
        let leave = || {
            let _scope = enter();
            (vec![7u32; 1000], Box::new(5u64))
        };
        let left = [leave(), leave()];
        assert!(kept() == before + 2);
        for _ in 0..3 {
            let _scope = enter();
            let other = vec![8u32; 1000];
            for (list, small) in &left {
                assert!(list.iter().all(|v| *v == 7) && **small == 5);
            }
            assert!(other.iter().all(|v| *v == 8));
        }
        for (mut list, small) in left {
            list.extend_from_slice(&[7; 1000]); // Which moves it.
            assert!(list.len() == 2000 && list.iter().all(|v| *v == 7));
            std::thread::spawn(move || drop(small)).join().unwrap();
        }
        assert!(kept() == before + 2);
    }

    #[test]
    fn panics() {
        let Some(_alone) = alone() else { return };
        let hook = std::panic::take_hook();
        std::panic::set_hook(Box::new(|_| {}));
        for outside in [false, true] {
            let result = catch_unwind(|| {
                let scope = enter();
                let item = vec![String::from("dropped by the panic"); 10];
                if outside {
                    scope.outside(|| panic!("{}", item[0].clone() + "!"));
                }
                panic!("{}", item[0]);
            });
            assert!(CURRENT.get().is_null());
            // The message has been allocated in the scope.
            let message = result.unwrap_err();
            let message = message.downcast_ref::<String>().unwrap();
            assert!(message.starts_with("dropped by the panic"));
        }
        std::panic::set_hook(hook);
    }
}
