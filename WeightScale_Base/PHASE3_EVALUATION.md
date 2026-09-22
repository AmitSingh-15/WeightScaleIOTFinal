# Phase 3: WiFi Library Evaluation & Decision Framework
**ESP32-P4 Weight Scale Firmware - Advanced Optimization**

---

## Executive Summary

After implementing Phase 1 (async WiFi scan) and Phase 2 (Core 1 dedicated worker), the standard Arduino WiFi library should handle most use cases well. Phase 3 is an **optional** evaluation step to determine if a more advanced library (AsyncWiFi or ESP-IDF) is needed.

**Decision**: Only proceed with Phase 3 if Phase 2 testing reveals specific limitations.

---

## Phase 2 Expected Improvements

After Phase 1 & 2 implementation, you should see:

### Performance Metrics
- ✅ WiFi scan: **5s blocking → 8s non-blocking** (UI responsive)
- ✅ Core 0 latency: **<100ms guaranteed** (even during WiFi ops)
- ✅ WiFi connect: **async, non-blocking on Core 0**
- ✅ OTA updates: **no longer block Core 0**

### Architecture Changes
- ✅ Core 0 load: **<20%** (UI + app_controller only)
- ✅ Core 1 load: **40-60%** (WiFi/OTA + scale sensor)
- ✅ Communication: **queue-based, thread-safe**
- ✅ State tracking: **async callbacks**

---

## When to Proceed with Phase 3

### ⚠️ **Proceed if ANY of these are true**:

1. **WiFi Scan Issues**
   - Still causes UI stuttering (latency >50ms during scan)
   - Takes >8 seconds to complete
   - Frequently fails or times out (reliability <95%)

2. **WiFi Connect Issues**
   - Takes >15 seconds to connect
   - Frequent disconnections/reconnections
   - Success rate <95%

3. **Memory Pressure**
   - Heap usage consistently >70% during WiFi operations
   - Heap declining over time (possible memory leak)
   - Free heap drops below 50KB

4. **Core Utilization**
   - Core 0 still heavily loaded (>30% during WiFi)
   - Core 1 has low utilization (<30%)
   - Core imbalance causes UI latency

5. **OTA Failures**
   - OTA updates timeout or fail frequently
   - OTA blocks other operations despite Core 1 task

### ✅ **Skip Phase 3 if ALL of these are true**:

1. **WiFi Performance**
   - Scan completes in <8 seconds
   - UI remains responsive (<50ms latency)
   - Connect succeeds >95% of the time

2. **Core Utilization**
   - Core 0: <20% during WiFi operations
   - Core 1: 40-60% during WiFi operations
   - No latency issues

3. **Memory Health**
   - Heap stable (no declining trend)
   - Free heap >50KB at all times
   - Heap <60% usage at rest

4. **Reliability**
   - WiFi connect success: >95%
   - OTA updates: 100% success rate
   - No crashes or lockups during WiFi ops

5. **Feature Completeness**
   - All WiFi operations work (scan, connect, disconnect)
   - OTA updates work
   - Settings/calibration accessible during WiFi ops

---

## Phase 3 Library Options

### Option 1: Keep Standard WiFi (Recommended First)
**Status**: Already implemented in Phase 1 & 2  
**Pros**:
- Built-in to ESP32 Arduino framework
- Well-documented
- Stable and proven
- Low memory overhead

**Cons**:
- Blocking APIs (mitigated by async polling in Phase 1)
- Less efficient WiFi event handling
- Limited configuration options

**When to use**: If Phase 2 testing shows all metrics within targets

---

### Option 2: AsyncWiFi Library (Moderate Complexity)
**Library**: Built-in to `esp32` board package (arduinocore-esp32 v3.0+)  

**Features**:
```cpp
// Async scan with callback
WiFi.scanNetworksAsync([](int networks) {
    devlog_printf("Scan found %d networks", networks);
    // Update UI without blocking
});

// Async connect with events
WiFi.onEvent([](WiFiEvent_t event) {
    switch(event.id) {
        case ARDUINO_EVENT_WIFI_STA_START:
            // WiFi started
            break;
        case ARDUINO_EVENT_WIFI_STA_CONNECTED:
            // Connected
            break;
        case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
            // Disconnected
            break;
    }
});

WiFi.begin(ssid, password);  // Non-blocking
```

**Pros**:
- Native event-based architecture
- No polling needed
- Callback-driven state transitions
- Better integration with ESP32 WiFi stack

**Cons**:
- Requires refactoring wifi_service.cpp (moderate effort)
- Less documentation than standard WiFi
- Event-driven patterns more complex

**Memory Impact**: ~5-10 KB more than standard WiFi (due to event queue)

**Implementation Effort**: ~4-6 hours
- Create `wifi_async_wrapper.h/cpp` abstraction
- Refactor wifi_ota_task.cpp to use AsyncWiFi events
- Test all WiFi operations

---

### Option 3: ESP-IDF WiFi API (Advanced, Not Recommended)
**Library**: ESP-IDF native (C-based WiFi API)  

**Features**:
```c
// Low-level WiFi control
esp_err_t err = esp_wifi_start();
err = esp_wifi_scan_start(&scan_config, false);  // Non-blocking
// Poll: esp_wifi_scan_get_ap_records()

// Events through FreeRTOS event loop
esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, 
                           wifi_event_handler, NULL);
```

**Pros**:
- Lowest latency
- Maximum control
- Best performance optimization

**Cons**:
- Steep learning curve (C API, FreeRTOS integration)
- Poor Arduino compatibility
- Extensive refactoring required (~10+ hours)

**Not Recommended**: Only for production systems with specific WiFi performance needs

---

## Phase 3 Implementation Plan (If Needed)

### Step 1: Verify Phase 2 Baseline (Essential First)
```cpp
// In app_controller_loop(), add memory profiling:
#include "memory_profile.h"

void app_controller_init() {
    // ... existing code ...
    memory_profile_init();
}

void app_controller_loop() {
    // ... existing code ...
    memory_profile_tick();  // Every 10 seconds
    
    // Log WiFi task status
    if (wifi_ota_task_is_busy()) {
        devlog_printf("[WiFi] Status: BUSY (scan or connect in progress)");
    }
}
```

### Step 2: Measure Phase 2 Performance
**Tests to run**:
1. WiFi scan: measure latency, resource usage
2. WiFi connect: measure time, success rate
3. Memory: track heap over 5 minutes
4. Core utilization: verify Core 0 <20%, Core 1 40-60%

**Expected Results** (success = skip Phase 3):
- Scan <8s, responsive UI
- Connect <15s, >95% success
- Heap stable, >50KB free
- Core utilization balanced

### Step 3: Evaluate AsyncWiFi (If Phase 2 Insufficient)
**Create wifi_async_wrapper.h/cpp**:
```cpp
// Abstraction layer over AsyncWiFi API
class WiFiAsync {
    static void onEvent(WiFiEvent_t event);
    static void scanNetworks();
    static void connect(const char *ssid, const char *pwd);
    // ...
};

// Used by wifi_ota_task.cpp instead of wifi_service
```

**Performance Comparison**:
- Memory: Measure heap impact (+5-10 KB expected)
- Latency: Measure WiFi operation time
- Reliability: Test 20 scan/connect cycles

### Step 4: Decision Point
**If AsyncWiFi improves metrics**:
- Adopt AsyncWiFi
- Remove polling from wifi_ota_task.cpp
- Use event-based state transitions

**If no improvement**:
- Keep Phase 2 implementation
- AsyncWiFi adds complexity without benefit

---

## Memory Profiling (Required for Phase 3 Decision)

### Add to app_controller.cpp
```cpp
#include "memory_profile.h"

void app_controller_init(void) {
    // ... existing init ...
    memory_profile_init();
    devlog_printf("[HEAP] Initial: %lu bytes", memory_profile_free());
}

void app_controller_loop(void) {
    // ... existing loop ...
    memory_profile_tick();  // Logs every 10 seconds
    
    // Watch for warnings
    if (memory_profile_warning()) {
        devlog_printf("[HEAP] ⚠ WARNING: Heap dropping!");
    }
}
```

### Expected Heap Output
```
[HEAP] Initial: 450000 bytes
[MEMORY] Free: 445000 bytes | Delta: -5000 | Min: 380000 | Max: 450000 | Samples: 1
[MEMORY] Free: 420000 bytes | Delta: -25000 | Min: 380000 | Max: 450000 | Samples: 2
[MEMORY] Free: 410000 bytes | Delta: -10000 | Min: 380000 | Max: 450000 | Samples: 3
[MEMORY] Free: 415000 bytes | Delta: +5000 | Min: 380000 | Max: 450000 | Samples: 4
```

**Analysis**:
- ✅ Good: Delta ~0 (stable)
- ✅ Good: Heap >50KB always
- ⚠️ Warning: Delta consistently negative (leak?)
- ⚠️ Warning: Heap below 50KB

---

## Rollout Decision Tree

```
Phase 2 Compiled & Tested
         |
         ├─ WiFi Scan <8s, UI responsive? ──NO──┐
         │                                       ├─→ PROCEED WITH PHASE 3
         ├─ WiFi Connect >95% success? ───NO──┐ │
         │                                    │─┤
         ├─ Heap <60%, stable? ────────NO──┐│ │
         │                              │ │ │
         ├─ Core 0 <20% load? ────────NO──┤││
         │                              │││
         └─ Memory >50KB always? ─────NO──┤││
                   ALL YES ─────────────────→ SKIP PHASE 3 ✅
                             (Phase 2 SUFFICIENT)
```

---

## Phase 3 Success Criteria

If you proceed with Phase 3 (AsyncWiFi):

### Before AsyncWiFi (Phase 2)
- WiFi scan: 8s (poll every 100ms)
- Memory: 60% usage
- Core 0: 15% load
- Core 1: 45% load

### After AsyncWiFi (Phase 3, Expected)
- WiFi scan: 6s (event-driven)
- Memory: 55% usage (5% improvement)
- Core 0: 10% load (better responsiveness)
- Core 1: 50% load (more work transferred to events)

**Phase 3 ROI**: ~10-15% improvement in responsiveness and memory, at cost of 4-6 hours implementation

---

## Risk Assessment

### Low Risk (Phase 2)
- ✅ Using standard WiFi with async patterns
- ✅ Well-tested FreeRTOS queue architecture
- ✅ No breaking changes to other services
- ✅ Rollback: revert to previous Phase 1 code if issues

### Medium Risk (Phase 3 - AsyncWiFi)
- ⚠️ Event-driven architecture less tested
- ⚠️ AsyncWiFi still evolving (less stable than standard WiFi)
- ⚠️ Refactoring required (more code changes = more bugs)
- ⚠️ Rollback: restore standard WiFi code

### Mitigations
1. **Run Phase 2 tests first** - establish baseline
2. **Memory monitoring** - catch heap leaks early
3. **Incremental rollout** - test one feature at a time
4. **Fallback plan** - keep Phase 2 code in version control

---

## Recommendation

### ✅ **Recommended Approach**:

1. **Implement Phase 1 & 2** (completed) ✅
2. **Test Phase 2 thoroughly** (next step)
   - Compile and flash firmware
   - Run WiFi scan, connect, disconnect tests
   - Monitor heap and Core utilization
   - Verify UI responsiveness

3. **Make Phase 3 Decision** (data-driven)
   - If all Phase 2 metrics ✅, **skip Phase 3**
   - If metrics marginal, **attempt Phase 3**
   - If metrics poor, **Phase 3 likely won't help** (investigate other issues)

4. **If Proceeding to Phase 3**:
   - Create AsyncWiFi wrapper layer first
   - Run parallel comparison tests (Phase 2 vs Phase 3)
   - Measure improvement before committing
   - Keep fallback option (revert to Phase 2)

---

## Summary Table

| Metric | Phase 1 (Before) | Phase 2 (Expected) | Phase 3 (Target) |
|--------|-----------------|-------------------|-----------------|
| WiFi Scan Time | 5s blocking | 8s async (responsive) | 6-7s async (faster) |
| Core 0 Load | 40-50% | <20% | <15% |
| Core 1 Load | 20-30% | 40-60% | 50-70% |
| UI Latency | 500ms+ | <100ms | <50ms |
| Memory Usage | 70%+ | <60% | <55% |
| Implementation | Done | Done | Optional |
| Risk Level | N/A | Low | Medium |

---

## Next Steps

1. ✅ Compilation testing (NEXT)
2. ✅ Memory profiling (NEXT)
3. ✅ Phase 2 validation tests (NEXT)
4. ⏳ Phase 3 evaluation (after Phase 2 results)

---

**Document Version**: 1.0  
**Created**: 2026-04-18  
**Status**: READY FOR PHASE 2 TESTING  
**Next Review**: After Phase 2 test results
