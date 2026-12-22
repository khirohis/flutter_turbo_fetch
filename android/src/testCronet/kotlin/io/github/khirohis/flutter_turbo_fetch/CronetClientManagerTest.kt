package io.github.khirohis.flutter_turbo_fetch

import android.content.Context
import org.chromium.net.CronetEngine
import org.mockito.Mockito
import java.util.Collections
import java.util.concurrent.CountDownLatch
import java.util.concurrent.Executors
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference
import kotlin.test.Test
import kotlin.test.assertEquals
import kotlin.test.assertFailsWith
import kotlin.test.assertFalse
import kotlin.test.assertIs
import kotlin.test.assertNull
import kotlin.test.assertSame
import kotlin.test.assertTrue

internal class CronetClientManagerTest {
    @Test
    fun constructor_andEnsureReady_doNotInstantiateEngineEagerly() {
        val builderCalls = AtomicInteger(0)
        val manager = CronetClientManager(
            defaultRawBuilderProvider = {
                builderCalls.incrementAndGet()
                createMockCronetBuilder()
            }
        )

        assertFalse(manager.isInitialized)
        assertNull(manager.tryAcquireIfInitialized())
        assertEquals(0, builderCalls.get())

        manager.ensureReady(Mockito.mock(Context::class.java))
        assertFalse(manager.isInitialized)
        assertNull(manager.tryAcquireIfInitialized())
        assertEquals(0, builderCalls.get())
    }

    @Test
    fun acquireEngine_lazilyCreatesAndReusesSingleSharedEngineWithDefaultOptions() {
        val factoryCalls = AtomicInteger(0)
        val createdEngine = FakeCronetEngine()
        val capturedContext = AtomicReference<Context?>()
        val mockBuilder = createMockCronetBuilder {
            factoryCalls.incrementAndGet()
            createdEngine
        }
        val manager = CronetClientManager(
            defaultRawBuilderProvider = { ctx ->
                capturedContext.set(ctx)
                mockBuilder
            }
        )

        val appContext = Mockito.mock(Context::class.java)
        val activityContext = Mockito.mock(Context::class.java)
        Mockito.`when`(activityContext.applicationContext).thenReturn(appContext)
        manager.ensureReady(activityContext)

        val firstEngine = manager.acquireEngine()
        val secondEngine = manager.acquireEngine()

        assertTrue(manager.isInitialized)
        assertEquals(1, factoryCalls.get())
        assertSame(appContext, capturedContext.get(), "Must normalize to applicationContext to avoid leaking Activity")
        assertSame(createdEngine, firstEngine)
        assertSame(createdEngine, secondEngine)
        assertSame(createdEngine, manager.tryAcquireIfInitialized())
        Mockito.verify(mockBuilder).enableHttp2(true)
        Mockito.verify(mockBuilder).enableQuic(false)
    }

    @Test
    fun acquireEngine_concurrentFirstAccess_invokesFactoryExactlyOnceAndRejectsConcurrentSetFactory() {
        val factoryCalls = AtomicInteger(0)
        val factoryEntered = CountDownLatch(1)
        val releaseFactory = CountDownLatch(1)
        val createdEngine = FakeCronetEngine()
        val manager = createTestCronetClientManager {
            factoryCalls.incrementAndGet()
            factoryEntered.countDown()
            assertTrue(releaseFactory.await(5, TimeUnit.SECONDS))
            createdEngine
        }
        manager.ensureReady(Mockito.mock(Context::class.java))

        val readerThreads = 6
        val concurrentReady = CountDownLatch(readerThreads + 1)
        val allDone = CountDownLatch(readerThreads + 2)
        val engines = Collections.synchronizedList(mutableListOf<CronetEngine>())
        val setFactoryError = AtomicReference<Throwable?>()
        val pool = Executors.newFixedThreadPool(readerThreads + 2)

        try {
            // Thread 1 enters the synchronized engine creation block and pauses deterministically.
            pool.execute {
                try {
                    engines.add(manager.acquireEngine())
                } finally {
                    allDone.countDown()
                }
            }
            assertTrue(factoryEntered.await(5, TimeUnit.SECONDS))

            // While thread 1 holds the initialization lock, launch concurrent readers and a setter.
            repeat(readerThreads) {
                pool.execute {
                    try {
                        concurrentReady.countDown()
                        engines.add(manager.acquireEngine())
                    } finally {
                        allDone.countDown()
                    }
                }
            }
            pool.execute {
                try {
                    concurrentReady.countDown()
                    manager.setEngineFactory { builder -> builder.build() }
                } catch (t: Throwable) {
                    setFactoryError.set(t)
                } finally {
                    allDone.countDown()
                }
            }

            assertTrue(concurrentReady.await(5, TimeUnit.SECONDS))
            releaseFactory.countDown()
            assertTrue(allDone.await(5, TimeUnit.SECONDS))
        } finally {
            pool.shutdownNow()
        }

        assertEquals(1, factoryCalls.get(), "Factory must be called exactly once under concurrent initialization")
        assertEquals(readerThreads + 1, engines.size)
        for (engine in engines) {
            assertSame(createdEngine, engine)
        }
        assertIs<IllegalStateException>(
            setFactoryError.get(),
            "setEngineFactory() racing with first initialization must fail with IllegalStateException"
        )
    }

    @Test
    fun acquireEngine_withoutContextOrWhenBuilderFails_throwsAndRemainsUninitialized() {
        val uninitializedManager = createTestCronetClientManager { FakeCronetEngine() }
        assertFailsWith<IllegalStateException> {
            uninitializedManager.acquireEngine()
        }
        assertFalse(uninitializedManager.isInitialized)

        val failingManager = CronetClientManager(
            defaultRawBuilderProvider = {
                throw UnsatisfiedLinkError("Cronet provider unavailable")
            }
        )
        // ensureReady must not crash eagerly even if provider setup is broken.
        failingManager.ensureReady(Mockito.mock(Context::class.java))
        assertFailsWith<UnsatisfiedLinkError> {
            failingManager.acquireEngine()
        }
        assertFalse(failingManager.isInitialized)
    }

    @Test
    fun ensureReady_doesNotBlockWhileEngineIsInitializing() {
        val factoryEntered = CountDownLatch(1)
        val releaseFactory = CountDownLatch(1)
        val initDone = CountDownLatch(1)
        val manager = createTestCronetClientManager {
            factoryEntered.countDown()
            assertTrue(releaseFactory.await(5, TimeUnit.SECONDS))
            FakeCronetEngine()
        }
        manager.ensureReady(Mockito.mock(Context::class.java))

        val pool = Executors.newSingleThreadExecutor()
        try {
            pool.execute {
                try {
                    manager.acquireEngine()
                } finally {
                    initDone.countDown()
                }
            }
            assertTrue(factoryEntered.await(5, TimeUnit.SECONDS))

            // While acquireEngine() holds the initialization lock, ensureReady() must return immediately.
            manager.ensureReady(Mockito.mock(Context::class.java))

            releaseFactory.countDown()
            assertTrue(initDone.await(5, TimeUnit.SECONDS))
        } finally {
            pool.shutdownNow()
        }
    }

    // -------------------------------------------------------------------------
    // Phase B (S5): Factory Reentrancy Safety & Lock-Free Hook Invocation
    // -------------------------------------------------------------------------

    @Test
    fun setEngineFactory_reentrantFromInsideFactoryCreate_throwsIllegalStateExceptionWithoutOverwriting() {
        val createdEngine = FakeCronetEngine()
        val reentrantSetError = AtomicReference<Throwable?>()
        val manager = createTestCronetClientManager { FakeCronetEngine() }
        manager.ensureReady(Mockito.mock(Context::class.java))

        manager.setEngineFactory { _ ->
            try {
                manager.setEngineFactory { builder -> builder.build() }
            } catch (t: Throwable) {
                reentrantSetError.set(t)
            }
            createdEngine
        }

        val acquired = manager.acquireEngine()
        assertSame(createdEngine, acquired)
        assertIs<IllegalStateException>(
            reentrantSetError.get(),
            "Reentrant setEngineFactory() inside create() must fail with IllegalStateException"
        )
    }

    @Test
    fun acquireEngine_reentrantFromInsideFactoryCreate_throwsIllegalStateExceptionWithoutStackOverflow() {
        val createdEngine = FakeCronetEngine()
        val reentrantAcquireError = AtomicReference<Throwable?>()
        val manager = createTestCronetClientManager { FakeCronetEngine() }
        manager.ensureReady(Mockito.mock(Context::class.java))

        manager.setEngineFactory { _ ->
            try {
                manager.acquireEngine()
            } catch (t: Throwable) {
                reentrantAcquireError.set(t)
            }
            createdEngine
        }

        val acquired = manager.acquireEngine()
        assertSame(createdEngine, acquired)
        assertIs<IllegalStateException>(
            reentrantAcquireError.get(),
            "Reentrant acquireEngine() inside create() must fail with IllegalStateException instead of StackOverflowError"
        )
    }

    @Test
    fun setEngineFactory_concurrentWhileFactoryIsRunning_failsImmediatelyWithoutBlockingOnFactoryLock() {
        val factoryEntered = CountDownLatch(1)
        val releaseFactory = CountDownLatch(1)
        val createdEngine = FakeCronetEngine()
        val manager = createTestCronetClientManager {
            factoryEntered.countDown()
            assertTrue(releaseFactory.await(5, TimeUnit.SECONDS))
            createdEngine
        }
        manager.ensureReady(Mockito.mock(Context::class.java))

        val pool = Executors.newSingleThreadExecutor()
        val initDone = CountDownLatch(1)
        try {
            pool.execute {
                try {
                    manager.acquireEngine()
                } finally {
                    initDone.countDown()
                }
            }
            assertTrue(factoryEntered.await(5, TimeUnit.SECONDS))

            // While factory is blocked, setEngineFactory() on another thread must fail immediately
            // (proving factory executes outside the registration lock without deadlock).
            assertFailsWith<IllegalStateException> {
                manager.setEngineFactory { builder -> builder.build() }
            }

            releaseFactory.countDown()
            assertTrue(initDone.await(5, TimeUnit.SECONDS))
        } finally {
            releaseFactory.countDown()
            pool.shutdownNow()
        }
    }
}
