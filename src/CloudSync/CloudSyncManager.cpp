#include "stdafx.h"
#include "CloudSyncManager.h"
#include "CloudAuth.h"
#include "CloudCrypto.h"
#include "CloudEncryption.h"
#include "../httplib.h"
#include "../json.hpp"
#include "../Options.h"
#include "../Clip.h"
#include "../sqlite/CppSQLite3.h"
#include "../CP_Main.h"
#include <set>

using json = nlohmann::json;

// Smaller pages keep the Base64/AES working set low; hasMore pagination
// (pageCount >= limit) still drains the queue, just in more requests.
const int CCloudSyncManager::CLOUD_PUSH_BATCH_SIZE = 50;

// FILETIME epoch is January 1, 1601. Unix epoch is January 1, 1970.
// Offset = 369 years * 365.25 days * 86400 seconds * 10000000 100-ns intervals
constexpr ULONGLONG FILETIME_EPOCH_OFFSET = 116444736000000000ULL;

// Helper: convert CString to std::string (with null safety)
static std::string CStringToStdString(const CString& str)
{
	if (str.IsEmpty())
		return std::string();
	CT2A utf8(str, CP_UTF8);
	if (utf8.m_psz == nullptr)
		return std::string();
	return std::string(utf8.m_psz);
}

void CCloudSyncManager::EnsureHttpClient()
{
	EnterCriticalSection(&m_csHttpClient);
	// Normalize URL: ensure https:// prefix
	CStringA serverUrlA(m_serverUrl);
	std::string url = serverUrlA.GetString();
	if (url.find("https://") != 0)
	{
		// Enforce HTTPS: reject plain http for security (consistent with CloudAuth)
		if (url.find("http://") == 0)
		{
			LogCloudSync("ERROR: HTTPS required, refusing to use plain HTTP.");
			m_httpClient.reset();
			m_httpClientUrl.Empty();
			LeaveCriticalSection(&m_csHttpClient);
			return;
		}
		// No scheme - default to https
		url = "https://" + url;
	}
	// Detect token change: if token differs from last used, force client rebuild
	if (m_httpClient && m_httpClientUrl == m_serverUrl)
	{
		CStringA currentToken = CGetSetOptions::GetCloudDeviceToken();
		if (m_lastHttpToken != currentToken)
		{
			m_httpClient.reset();
			m_httpClientUrl.Empty();
		}
	}
	if (!m_httpClient || m_httpClientUrl != m_serverUrl)
	{
		m_httpClient = std::make_shared<httplib::Client>(url);
		m_httpClient->set_connection_timeout(10, 0);
		m_httpClient->set_read_timeout(30, 0);
		m_httpClient->set_write_timeout(30, 0);
		m_deviceToken = CGetSetOptions::GetCloudDeviceToken();
		m_lastHttpToken = m_deviceToken;
		m_httpClient->set_default_headers({
			{"Authorization", "Bearer " + std::string(CStringA(m_deviceToken))}
		});
		m_httpClientUrl = m_serverUrl;
	}
	LeaveCriticalSection(&m_csHttpClient);
}

BOOL CCloudSyncManager::IsEncryptionExpected()
{
	return CGetSetOptions::GetCloudSyncEncryptionEnabled();
}

CCloudSyncManager::CCloudSyncManager()
	: m_hStopEvent(nullptr)
	, m_hWsTrigger(nullptr)
	, m_pSyncThread(nullptr)
	, m_pWsThread(nullptr)
	, m_cryptoInitialized(FALSE)
	, m_lastSyncTime(0)
	, m_nActiveQuickSyncThreads(0)
	, m_bFirstPushInProgress(0)
	, m_pWsClient(nullptr)
	, m_lastPushTime(0)
	, m_wsReconnectDelay(1000)
	, m_pEncRetryThread(nullptr)
	, m_hEncRetryStop(nullptr)
	, m_forceOverrideLocal(0)
	, m_forceOverrideRemote(0)
	, m_lastSyncSuccessTime(0)
	, m_bStopCalled(false)
	, m_bReinitializing(0)
{
	InitializeCriticalSection(&m_csSync);
	InitializeCriticalSection(&m_csHttpClient);
	InitializeCriticalSection(&m_csGroupsPush);
	InitializeCriticalSection(&m_csWsClient);
	InitializeCriticalSection(&m_csStatus);
}

CCloudSyncManager::~CCloudSyncManager()
{
	if (!m_bStopCalled) {
		Stop();
	}

	// Last line of defense against use-after-free: if Stop() timed out, give
	// detached worker threads one final bounded chance to finish before this
	// object's memory (including its CRITICAL_SECTIONs) disappears. Threads
	// poll the stop event between network calls, so they exit as soon as the
	// in-flight request returns.
	BOOL bAllThreadsDead = (m_pSyncThread == nullptr && m_pWsThread == nullptr &&
		m_pEncRetryThread == nullptr && m_nActiveQuickSyncThreads == 0);
	if (!bAllThreadsDead)
	{
		LogCloudSync(_T("~CCloudSyncManager: threads still active, waiting up to 30s for them to exit"));
		WaitForAllThreads(30000);
		bAllThreadsDead = (m_pSyncThread == nullptr && m_pWsThread == nullptr &&
			m_pEncRetryThread == nullptr && m_nActiveQuickSyncThreads == 0);
	}

	if (bAllThreadsDead)
	{
		DeleteCriticalSection(&m_csSync);
		DeleteCriticalSection(&m_csHttpClient);
		DeleteCriticalSection(&m_csGroupsPush);
		DeleteCriticalSection(&m_csWsClient);
		DeleteCriticalSection(&m_csStatus);
	}
	else
	{
		LogCloudSync(_T("~CCloudSyncManager: threads STILL active after final wait, skipping CriticalSection cleanup"));
		// Threads may still touch the shared HTTP client. reset() drops our
		// reference: if a thread already copied the shared_ptr the client
		// object outlives this manager, otherwise it is freed here. The OS
		// reclaims the remaining memory at process exit.
		m_httpClient.reset();
	}
}

BOOL CCloudSyncManager::Initialize()
{
	m_serverUrl = CGetSetOptions::GetCloudServerUrl();
	if (m_serverUrl.IsEmpty())
	{
		m_serverUrl = CLOUD_DEFAULT_SERVER_URL;
	}
	m_deviceToken = CGetSetOptions::GetCloudDeviceToken();
	m_deviceId = CGetSetOptions::GetCloudDeviceId();

	// Restore lastSyncTime from registry (persisted across restarts)
	m_lastSyncTime = (time_t)CGetSetOptions::GetCloudLastSyncTime();
	if (m_lastSyncTime > 0)
	{
		CString msg;
		CTime lastSync(m_lastSyncTime);
		msg.Format(_T("Restored lastSyncTime from registry: %s"), lastSync.Format(_T("%Y-%m-%d %H:%M:%S")));
		LogCloudSync(msg);
	}

	// Restore lastPushTime from registry (separate push cursor)
	m_lastPushTime = (time_t)CGetSetOptions::GetCloudLastPushTime();
	if (m_lastPushTime == 0)
		m_lastPushTime = m_lastSyncTime;

	// If no device ID is stored, generate one (will be overwritten on login)
	if (m_deviceId.IsEmpty())
	{
		// Generate a temporary device ID from computer name
		TCHAR szComputerName[MAX_COMPUTERNAME_LENGTH + 1];
		DWORD dwSize = ARRAYSIZE(szComputerName);
		if (GetComputerName(szComputerName, &dwSize))
		{
			CStringA tempId;
			CT2A computerNameA(szComputerName, CP_UTF8);
			tempId.Format("device-%s", (LPCSTR)computerNameA);
			m_deviceId = tempId;
		}
		else
		{
			m_deviceId = "device-unknown";
		}
	}

	if (!CCloudAuth::IsLoggedIn())
	{
		LogCloudSync(_T("Not logged in, skipping sync initialization."));
		return FALSE;
	}

	// Ensure remote ID mapping table exists (M1)
	EnsureMappingTable();

	// Initialize encryption (best effort, log warning if fails)
	if (!InitializeEncryption())
	{
		if (IsEncryptionExpected())
		{
			// User has encryption enabled but initialization failed — abort
			LogCloudSync(_T("CRITICAL: Encryption is enabled but failed to initialize. Aborting sync initialization."));

			// Set persistent flag so OptionCloud can show recovery prompt even if 997 message is lost
			CGetSetOptions::SetCloudEncryptionNeedsRecovery(TRUE);

			CWnd* pMainWnd = AfxGetMainWnd();
			if (pMainWnd != nullptr)
			{
				::PostMessage(pMainWnd->GetSafeHwnd(), WM_CLOUD_AUTH_REQUIRED, 997, 0);
			}

			// Start background retry with exponential backoff (max 12 attempts, ~2h window)
			StartEncryptionRetry();
			return FALSE;
		}
		else
		{
			// User did not enable encryption — continue without it (degraded mode)
			LogCloudSync(_T("WARNING: Encryption initialization failed, continuing without encryption."));
			
			// Show user-friendly warning via main window
			CWnd* pMainWnd = AfxGetMainWnd();
			if (pMainWnd != nullptr)
			{
				// Post custom message to notify encryption issue
				::PostMessage(pMainWnd->GetSafeHwnd(), WM_CLOUD_AUTH_REQUIRED, 999, 0);
			}
			
			LogCloudSync(_T("WARNING: Encryption not initialized, clips will sync unencrypted."));
		}
	}

	// Create stop event once for the manager lifetime. It is intentionally
	// never closed/recreated by Reinitialize: detached worker threads may
	// still hold this handle, and recreating it would turn their waits into
	// WAIT_FAILED (which the old loop treated as "keep syncing", spawning a
	// second concurrent sync thread). ReinitializeSync resets it instead.
	if (m_hStopEvent == nullptr)
	{
		m_hStopEvent = CreateEvent(nullptr, TRUE, FALSE, nullptr);
		if (m_hStopEvent == nullptr)
		{
			LogCloudSync(_T("Failed to create stop event."));
			return FALSE;
		}
	}

	// Create WS trigger event. ReinitializeSync only reaches here after the
	// previous threads have fully exited, so closing the old (leaked) handle
	// is safe and keeps repeated re-inits from leaking event handles.
	if (m_hWsTrigger != nullptr)
	{
		CloseHandle(m_hWsTrigger);
		m_hWsTrigger = nullptr;
	}
	m_hWsTrigger = CreateEvent(nullptr, TRUE, FALSE, nullptr);
	if (m_hWsTrigger == nullptr)
	{
		LogCloudSync(_T("Failed to create WS trigger event."));
		// NOTE: m_hStopEvent is lifetime-managed (never closed here).
		return FALSE;
	}

	// Create sync thread (suspended, then resumed)
	m_pSyncThread = AfxBeginThread(SyncThreadProc, this, THREAD_PRIORITY_NORMAL, 0, CREATE_SUSPENDED);
	if (m_pSyncThread == nullptr)
	{
		LogCloudSync(_T("Failed to create sync thread."));
		CloseHandle(m_hWsTrigger);
		m_hWsTrigger = nullptr;
		// NOTE: m_hStopEvent is lifetime-managed (never closed here).
		return FALSE;
	}

	m_pSyncThread->m_bAutoDelete = FALSE;
	m_pSyncThread->ResumeThread();

	// Start WebSocket listener thread (H4)
	StartWebSocket();

	LogCloudSync(_T("Initialized successfully."));
	return TRUE;
}

BOOL CCloudSyncManager::ReinitializeSync()
{
	// Guard against re-entrant/concurrent reinit (e.g. repeated 401 messages
	// arriving while a previous reinit is still stopping threads).
	if (InterlockedExchange(&m_bReinitializing, 1) == 1)
	{
		LogCloudSync(_T("ReinitializeSync: already in progress, skipping."));
		return FALSE;
	}

	LogCloudSync(_T("ReinitializeSync: stopping and restarting sync..."));

	BOOL bRet = FALSE;
	try
	{
	// Stop cleans up events, sync thread, WS thread (safe even if nothing was created)
	Stop();

	// "停干净再重启": never start a new sync thread while the old one may
	// still be running — two concurrent sync threads would interleave cursors.
	// Stop() detached (rather than joined) threads that were stuck in HTTP;
	// give them a bounded window to actually exit before restarting.
	CWinThread* pSyncThread = nullptr;
	EnterCriticalSection(&m_csSync);
	if (m_pSyncThread != nullptr)
	{
		pSyncThread = m_pSyncThread;
	}
	LeaveCriticalSection(&m_csSync);

	if (pSyncThread != nullptr)
	{
		DWORD dwWait = WaitForSingleObject(pSyncThread->m_hThread, 5000);
		if (dwWait == WAIT_OBJECT_0)
		{
			// Unpublish the pointer under the readers' lock before deleting
			// the object, so async workers polling m_pSyncThread never see a
			// dangling pointer.
			EnterCriticalSection(&m_csSync);
			if (m_pSyncThread == pSyncThread)
				m_pSyncThread = nullptr;
			LeaveCriticalSection(&m_csSync);
			delete pSyncThread;
		}
	}
	if (m_pWsThread != nullptr)
	{
		DWORD dwWait = WaitForSingleObject(m_pWsThread->m_hThread, 5000);
		if (dwWait == WAIT_OBJECT_0)
		{
			delete m_pWsThread;
			m_pWsThread = nullptr;
		}
	}
	if (m_pSyncThread != nullptr || m_pWsThread != nullptr)
	{
		// Old threads still alive: refuse to restart. The stop event stays
		// signaled so they exit as soon as their current operation completes;
		// the next sync trigger will retry the restart then.
		LogCloudSync(_T("ReinitializeSync: old threads still running, restart deferred."));
	}
	else
	{
		// Old threads confirmed dead: reset the (lifetime-managed) stop event
		// so the new thread starts unsignaled.
		if (m_hStopEvent != nullptr)
			ResetEvent(m_hStopEvent);
		m_bStopCalled = false;

		// Reset crypto flag so InitializeEncryption re-reads from registry
		EnterCriticalSection(&m_csSync);
		m_cryptoInitialized = FALSE;
		LeaveCriticalSection(&m_csSync);

		// Re-run full init — reads settings, creates events, thread, WS
		bRet = Initialize();
	}
	}
	catch (...)
	{
		LogCloudSync(_T("ReinitializeSync: exception, restart aborted"));
		bRet = FALSE;
	}

	InterlockedExchange(&m_bReinitializing, 0);
	return bRet;
}

// ---------------------------------------------------------------------------
// Encryption retry: background thread with exponential backoff
// Triggered when encryption is expected but DEK is lost at startup.
// Retries up to 12 times (~2 hour window), then stops permanently.
// ---------------------------------------------------------------------------
void CCloudSyncManager::StartEncryptionRetry()
{
	if (m_pEncRetryThread != nullptr)
	{
		LogCloudSync(_T("StartEncryptionRetry: retry thread already running, skipping"));
		return;
	}

	m_hEncRetryStop = CreateEvent(nullptr, TRUE, FALSE, nullptr);
	if (m_hEncRetryStop == nullptr)
	{
		LogCloudSync(_T("StartEncryptionRetry: failed to create stop event"));
		return;
	}

	m_pEncRetryThread = AfxBeginThread(EncryptionRetryThreadProc, this, THREAD_PRIORITY_BELOW_NORMAL, 0, CREATE_SUSPENDED);
	if (m_pEncRetryThread == nullptr)
	{
		LogCloudSync(_T("StartEncryptionRetry: failed to create thread"));
		CloseHandle(m_hEncRetryStop);
		m_hEncRetryStop = nullptr;
		return;
	}

	m_pEncRetryThread->m_bAutoDelete = FALSE;
	m_pEncRetryThread->ResumeThread();
	LogCloudSync(_T("StartEncryptionRetry: retry thread started"));
}

void CCloudSyncManager::StopEncryptionRetry()
{
	if (m_hEncRetryStop != nullptr)
	{
		SetEvent(m_hEncRetryStop);
	}

	if (m_pEncRetryThread != nullptr)
	{
		DWORD dwWait = WaitForSingleObject(m_pEncRetryThread->m_hThread, 1000);
		if (dwWait == WAIT_OBJECT_0)
		{
			LogCloudSync(_T("StopEncryptionRetry: retry thread exited cleanly."));
			delete m_pEncRetryThread;
			m_pEncRetryThread = nullptr;
		}
		else
		{
			LogCloudSync(_T("StopEncryptionRetry: retry thread did not exit within 1s, detaching."));
			// Leave CWinThread alive — WaitForAllThreads will wait again and delete it
		}
	}

	if (m_hEncRetryStop != nullptr)
	{
		CloseHandle(m_hEncRetryStop);
		m_hEncRetryStop = nullptr;
	}
}

UINT CCloudSyncManager::EncryptionRetryThreadProc(LPVOID pParam)
{
	CCloudSyncManager* pThis = static_cast<CCloudSyncManager*>(pParam);
	if (pThis == nullptr)
		return 1;

	LogCloudSync(_T("EncryptionRetryThreadProc: started"));

	// Exponential backoff: 30s, 60s, 120s, 240s, 480s, 600s (cap), ...
	const DWORD baseDelay = 30 * 1000;
	const DWORD maxDelay  = 10 * 60 * 1000;
	const int   maxRetries = 12;

	for (int attempt = 1; attempt <= maxRetries; attempt++)
	{
		// Calculate delay: 30s × 2^(attempt-1), capped at 10min
		DWORD delay;
		if (attempt == 1)
			delay = baseDelay;
		else
			delay = min(baseDelay * (1 << (attempt - 1)), maxDelay);

		// Wait for delay or stop signal
		DWORD dwWait = WaitForSingleObject(pThis->m_hEncRetryStop, delay);
		if (dwWait == WAIT_OBJECT_0)
		{
			LogCloudSync(_T("EncryptionRetryThreadProc: stop signaled, exiting"));
			return 0;
		}

		CString msg;
		msg.Format(_T("EncryptionRetryThreadProc: attempt %d/%d"), attempt, maxRetries);
		LogCloudSync(msg);

		if (pThis->InitializeEncryption())
		{
			LogCloudSync(_T("EncryptionRetryThreadProc: encryption recovery succeeded"));

			// Clear persistent recovery flag
			CGetSetOptions::SetCloudEncryptionNeedsRecovery(FALSE);

			// Post reinit request to main thread to avoid deadlock
			// (ReinitializeSync calls Stop which waits on this thread)
			CWnd* pMainWnd = AfxGetMainWnd();
			if (pMainWnd != nullptr)
			{
				::PostMessage(pMainWnd->GetSafeHwnd(), WM_CLOUD_REINIT_SYNC, 0, 0);
			}
			return 0;
		}

		LogCloudSync(_T("EncryptionRetryThreadProc: attempt failed, will retry"));
	}

	CString msg;
	msg.Format(_T("EncryptionRetryThreadProc: all %d attempts exhausted, giving up"), maxRetries);
	LogCloudSync(msg);
	return 1;
}

void CCloudSyncManager::Stop()
{
	StopEncryptionRetry();

	if (m_hStopEvent != nullptr)
	{
		SetEvent(m_hStopEvent);
	}

	// Wait for the sync thread outside the lock (SyncThreadProc itself uses
	// m_csSync, so holding the lock while waiting could deadlock), then
	// unpublish and delete the CWinThread under the lock so async workers
	// polling m_pSyncThread never observe a dangling pointer.
	CWinThread* pSyncThread = nullptr;
	EnterCriticalSection(&m_csSync);
	if (m_pSyncThread != nullptr)
	{
		pSyncThread = m_pSyncThread;
	}
	LeaveCriticalSection(&m_csSync);

	if (pSyncThread != nullptr)
	{
		DWORD dwWait = WaitForSingleObject(pSyncThread->m_hThread, 1000);
		if (dwWait == WAIT_OBJECT_0)
		{
			LogCloudSync(_T("Sync thread exited cleanly."));
			EnterCriticalSection(&m_csSync);
			if (m_pSyncThread == pSyncThread)
				m_pSyncThread = nullptr;
			LeaveCriticalSection(&m_csSync);
			delete pSyncThread;
		}
		else
		{
			LogCloudSync(_T("WARNING: Sync thread did not exit within 1s, detaching."));
			// Leave CWinThread alive and the member pointer set —
			// WaitForAllThreads (destructor) will wait again and delete it.
		}
	}

	// Wait for all active quick-push threads to complete (up to 1 second).
	DWORD waitStart = GetTickCount();
	while (m_nActiveQuickSyncThreads > 0)
	{
		Sleep(50);
		if (GetTickCount() - waitStart > 1000)
		{
			LogCloudSync("WARNING: Timeout waiting for quick-push threads to complete.");
			break;
		}
	}
	if (m_nActiveQuickSyncThreads == 0)
	{
		LogCloudSync("All quick-push threads completed.");
	}

	// Stop WebSocket thread (H4)
	StopWebSocket();

	// NOTE: m_hWsTrigger is intentionally NOT closed here (same rationale as
	// m_hStopEvent below): the WS thread snapshots this handle for
	// WaitForMultipleObjects, and closing it here could race with that wait
	// (or a recycled handle value). The OS reclaims it at process exit.

	m_bStopCalled = true;

	// NOTE: m_hStopEvent is intentionally NOT closed here.
	// Threads may still be running after timeout-based detach
	// and they read m_hStopEvent in their loops. Closing it would cause WAIT_FAILED
	// on already-stopped threads, making them unable to detect the stop signal.
	// The event handle is a kernel object; the OS will clean it up on process exit.
}

BOOL CCloudSyncManager::WaitForAllThreads(DWORD timeoutMs)
{
	// Collect all thread handles to wait for
	HANDLE handles[3] = { NULL, NULL, NULL };
	int count = 0;

	if (m_pSyncThread != nullptr)
	{
		handles[count++] = m_pSyncThread->m_hThread;
	}
	if (m_pWsThread != nullptr)
	{
		handles[count++] = m_pWsThread->m_hThread;
	}
	if (m_pEncRetryThread != nullptr)
	{
		handles[count++] = m_pEncRetryThread->m_hThread;
	}

	if (count == 0 && m_nActiveQuickSyncThreads == 0)
	{
		return TRUE; // No threads to wait for
	}

	// Use deadline-based timeout to ensure total wait doesn't exceed timeoutMs
	DWORD deadline = GetTickCount() + timeoutMs;

	// Wait for all tracked thread handles
	if (count > 0)
	{
		DWORD remaining = deadline - GetTickCount();
		if (remaining == 0 || remaining > timeoutMs) // overflow check
		{
			remaining = timeoutMs;
		}
		DWORD dwWait = WaitForMultipleObjects(count, handles, TRUE, remaining);
		if (dwWait == WAIT_TIMEOUT)
		{
			LogCloudSync(_T("WARNING: Timeout waiting for CloudSync threads to exit."));
			return FALSE;
		}
		if (dwWait == WAIT_FAILED)
		{
			LogCloudSync(_T("ERROR: WaitForMultipleObjects failed in WaitForAllThreads."));
			return FALSE;
		}

		// All threads exited - delete CWinThread objects. Unpublish the sync
		// thread pointer under the readers' lock before deleting the object.
		EnterCriticalSection(&m_csSync);
		CWinThread* pSyncThread = m_pSyncThread;
		m_pSyncThread = nullptr;
		LeaveCriticalSection(&m_csSync);
		if (pSyncThread != nullptr)
		{
			delete pSyncThread;
		}
		if (m_pWsThread != nullptr)
		{
			delete m_pWsThread;
			m_pWsThread = nullptr;
		}
		if (m_pEncRetryThread != nullptr)
		{
			delete m_pEncRetryThread;
			m_pEncRetryThread = nullptr;
		}
	}

	// Wait for active quick-push threads to complete (use remaining time)
	if (m_nActiveQuickSyncThreads > 0)
	{
		while (m_nActiveQuickSyncThreads > 0)
		{
			Sleep(50);
			if (GetTickCount() > deadline)
			{
				LogCloudSync("WARNING: Timeout waiting for quick-push threads in WaitForAllThreads.");
				return FALSE;
			}
		}
	}

	return TRUE;
}

void CCloudSyncManager::SignalStop()
{
	if (m_hStopEvent != nullptr)
	{
		SetEvent(m_hStopEvent);
	}
	// Do NOT wait for threads or close handles - process is exiting, OS handles cleanup
}

void CCloudSyncManager::SignalStopEarly()
{
	// Signal encryption retry to stop (no wait)
	if (m_hEncRetryStop != nullptr)
	{
		SetEvent(m_hEncRetryStop);
	}

	// Signal sync and WS threads to stop (no wait)
	if (m_hStopEvent != nullptr)
	{
		SetEvent(m_hStopEvent);
	}

	LogCloudSync(_T("SignalStopEarly: stop events signaled, threads have head start."));
}

void CCloudSyncManager::OnClipAdded(void* pClip)
{
	UNREFERENCED_PARAMETER(pClip);

	if (!CGetSetOptions::GetCloudPushOnCopy())
	{
		LogCloudSync(_T("Clip added - push on copy disabled, skipping quick sync."));
		return;
	}

	// Trigger an immediate sync when a new clip is added
	// This ensures the new clip is pushed to the cloud quickly
	LogCloudSync(_T("Clip added - triggering cloud sync."));

	// SAFETY: Use a local copy of the pointer and add a guard flag
	// to prevent use-after-free if the sync manager is destroyed
	// while the fire-and-forget thread is running.
	EnterCriticalSection(&m_csSync);
	BOOL bShouldSync = (m_pSyncThread != nullptr && m_hStopEvent != nullptr);
	if (bShouldSync)
	{
		// Increment a reference-like counter to track active quick-push threads
		m_nActiveQuickSyncThreads++;
	}
	LeaveCriticalSection(&m_csSync);

	if (!bShouldSync)
	{
		LogCloudSync("Skip quick-push: sync already stopping or not running.");
		return;
	}

	// Use static thread proc with context struct
	QuickSyncContext* ctx = new QuickSyncContext;
	ctx->pManager = this;
	ctx->pCounter = &m_nActiveQuickSyncThreads;
	ctx->pCS = &m_csSync;
	ctx->hStopEvent = m_hStopEvent;

	if (AfxBeginThread(QuickSyncThreadProc, ctx) == nullptr)
	{
		LogCloudSync("Failed to spawn quick-push thread.");
		EnterCriticalSection(&m_csSync);
		m_nActiveQuickSyncThreads--;
		LeaveCriticalSection(&m_csSync);
		delete ctx;
	}
	else
	{
		LogCloudSync("Spawned quick-push thread.");
	}
}

UINT CCloudSyncManager::QuickSyncThreadProc(LPVOID pParam)
{
	QuickSyncContext* ctx = static_cast<QuickSyncContext*>(pParam);
	if (!ctx || !ctx->pManager)
	{
		// Keep the active-thread counter balanced so Stop()'s bounded wait
		// does not overshoot by one second per leaked spawn.
		if (ctx && ctx->pCounter)
			(*ctx->pCounter)--;
		delete ctx;
		return 1;
	}

	CCloudSyncManager* pThis = static_cast<CCloudSyncManager*>(ctx->pManager);

	try
	{
		// SAFETY: probe the lifetime-managed stop event instead of reading
		// m_pSyncThread: Stop() deletes that pointer without holding pCS, so
		// reading it here would be a data race. m_hStopEvent is never closed
		// or nulled, and Stop() signals it, making this check race-free.
		EnterCriticalSection(ctx->pCS);
		BOOL bAlive = (pThis->m_hStopEvent != nullptr);
		if (bAlive)
			bAlive = (WaitForSingleObject(pThis->m_hStopEvent, 0) != WAIT_OBJECT_0);
		if (bAlive)
		{
			// Release the lock before doing actual work (long-running)
			LeaveCriticalSection(ctx->pCS);

			// Check stop event before starting work
			if (WaitForSingleObject(ctx->hStopEvent, 0) == WAIT_OBJECT_0)
			{
				LogCloudSync("Quick-push: stop signaled, exiting.");
				EnterCriticalSection(ctx->pCS);
				(*ctx->pCounter)--;
				LeaveCriticalSection(ctx->pCS);
				delete ctx;
				return 0;
			}

			// Check force upload flag (one-shot, auto-reset)
			BOOL bForce = InterlockedExchange(&pThis->m_forceOverrideRemote, 0) == 1;

			auto newGroupIds = pThis->PushGroups();

			// Check stop event between PushGroups and PushNewClips
			if (WaitForSingleObject(ctx->hStopEvent, 0) == WAIT_OBJECT_0)
			{
				LogCloudSync("Quick-push: stop signaled after PushGroups, exiting.");
				// Rollback newly created groups from partial push
				for (const auto& gid : newGroupIds)
				{
					pThis->DeleteRemoteGroup(gid);
				}
				EnterCriticalSection(ctx->pCS);
				(*ctx->pCounter)--;
				LeaveCriticalSection(ctx->pCS);
				delete ctx;
				return 0;
			}

			if (!pThis->PushNewClips(bForce))
			{
				// PushNewClips failed - rollback newly created groups
				for (const auto& gid : newGroupIds)
				{
					pThis->DeleteRemoteGroup(gid);
				}
				EnterCriticalSection(&pThis->m_csStatus);
				pThis->m_csSyncStatus = _T("Error");
				pThis->m_csLastError = _T("Quick push failed");
				LeaveCriticalSection(&pThis->m_csStatus);
			}
			else
			{
				EnterCriticalSection(&pThis->m_csStatus);
				pThis->m_csSyncStatus = _T("");
				pThis->m_csLastError = _T("");
				pThis->m_lastSyncSuccessTime = time(nullptr);
				LeaveCriticalSection(&pThis->m_csStatus);
			}
		}
		else
		{
			LeaveCriticalSection(ctx->pCS);
			LogCloudSync("Quick-push skipped: manager shutting down.");
		}
	}
	catch (...)
	{
		LogCloudSync(_T("QuickSyncThreadProc: exception caught, ensuring counter decrement."));
	}

	// Decrement the active thread counter
	EnterCriticalSection(ctx->pCS);
	(*ctx->pCounter)--;
	LeaveCriticalSection(ctx->pCS);

	delete ctx;
	return 0;
}

// ---------------------------------------------------------------------------
// Async delete/dont-sync notification: fire-and-forget worker so the UI
// thread never performs blocking HTTP during clip/group deletion.
// ---------------------------------------------------------------------------
enum { DSA_DELETE_CLIPS = 1, DSA_DONT_SYNC = 2, DSA_DELETE_GROUP = 3 };

BOOL CCloudSyncManager::QueueDeleteSyncAction(int action, const std::vector<int>& localClipIds, int localGroupId)
{
	DeleteSyncContext* ctx = new DeleteSyncContext;
	ctx->pManager = this;
	ctx->pCounter = &m_nActiveQuickSyncThreads;
	ctx->pCS = &m_csSync;
	ctx->hStopEvent = m_hStopEvent;
	ctx->action = action;
	ctx->localClipIds = localClipIds;
	ctx->localGroupId = localGroupId;

	EnterCriticalSection(&m_csSync);
	BOOL bShouldRun = (m_pSyncThread != nullptr && m_hStopEvent != nullptr);
	if (bShouldRun)
	{
		m_nActiveQuickSyncThreads++;
	}
	LeaveCriticalSection(&m_csSync);

	if (!bShouldRun)
	{
		LogCloudSync("Skip delete-sync: manager shutting down or not running.");
		delete ctx;
		return FALSE;
	}

	if (AfxBeginThread(DeleteSyncThreadProc, ctx) == nullptr)
	{
		LogCloudSync("Failed to spawn delete-sync thread.");
		EnterCriticalSection(&m_csSync);
		m_nActiveQuickSyncThreads--;
		LeaveCriticalSection(&m_csSync);
		delete ctx;
		return FALSE;
	}

	return TRUE;
}

UINT CCloudSyncManager::DeleteSyncThreadProc(LPVOID pParam)
{
	DeleteSyncContext* ctx = static_cast<DeleteSyncContext*>(pParam);
	if (!ctx || !ctx->pManager || !ctx->pCounter || !ctx->pCS)
	{
		delete ctx;
		return 1;
	}

	CCloudSyncManager* pThis = static_cast<CCloudSyncManager*>(ctx->pManager);

	try
	{
		// Same race-free liveness check as QuickSyncThreadProc: probe the
		// lifetime-managed stop event instead of reading m_pSyncThread, which
		// Stop() deletes without holding pCS.
		EnterCriticalSection(ctx->pCS);
		BOOL bAlive = (pThis->m_hStopEvent != nullptr);
		if (bAlive)
			bAlive = (WaitForSingleObject(pThis->m_hStopEvent, 0) != WAIT_OBJECT_0);
		if (bAlive)
		{
			LeaveCriticalSection(ctx->pCS);

			if (WaitForSingleObject(ctx->hStopEvent, 0) == WAIT_OBJECT_0)
			{
				LogCloudSync("delete-sync: stop signaled, exiting.");
				EnterCriticalSection(ctx->pCS);
				(*ctx->pCounter)--;
				LeaveCriticalSection(ctx->pCS);
				delete ctx;
				return 0;
			}

			switch (ctx->action)
			{
				case DSA_DELETE_CLIPS:
					pThis->DeleteRemoteClipsInternal(ctx->localClipIds);
					break;
				case DSA_DONT_SYNC:
					pThis->MarkClipsDontSyncInternal(ctx->localClipIds);
					break;
				case DSA_DELETE_GROUP:
					pThis->OnGroupDeletedInternal(ctx->localGroupId);
					break;
				default:
					break;
			}
		}
		else
		{
			LeaveCriticalSection(ctx->pCS);
			LogCloudSync("delete-sync skipped: manager shutting down.");
		}
	}
	catch (...)
	{
		LogCloudSync(_T("DeleteSyncThreadProc: exception caught, ensuring counter decrement."));
	}

	EnterCriticalSection(ctx->pCS);
	(*ctx->pCounter)--;
	LeaveCriticalSection(ctx->pCS);

	delete ctx;
	return 0;
}

std::unique_ptr<httplib::Client> CCloudSyncManager::CreateShortTimeoutHttpClient()
{
	EnterCriticalSection(&m_csSync);
	CString serverUrl = m_serverUrl;
	LeaveCriticalSection(&m_csSync);

	CStringA serverUrlA(serverUrl);
	std::string url = serverUrlA.GetString();
	if (url.find("https://") != 0)
	{
		// Enforce HTTPS: reject plain http for security (consistent with CloudAuth)
		if (url.find("http://") == 0)
		{
			LogCloudSync("ERROR: HTTPS required, refusing to use plain HTTP.");
			return nullptr;
		}
		url = "https://" + url;
	}

	auto client = std::make_unique<httplib::Client>(url);
	client->set_connection_timeout(3, 0);
	client->set_read_timeout(10, 0);
	client->set_write_timeout(10, 0);
	client->set_default_headers({
		{"Authorization", "Bearer " + std::string(CStringA(CGetSetOptions::GetCloudDeviceToken()))}
	});
	return client;
}

httplib::Result CCloudSyncManager::PostShortTimeout(const char* path, const std::string& body)
{
	auto client = CreateShortTimeoutHttpClient();
	httplib::Result res = client ? client->Post(path, body, "application/json") : httplib::Result();

	// On 401/403 the access token (15min TTL) has likely expired: refresh it
	// and retry once, mirroring the main sync paths (PushNewClips/PullChanges).
	// Without this the delete/dont-sync notice is silently dropped while the
	// cloud copy survives (and can later "resurrect" the clip on this device).
	if (res && (res->status == 401 || res->status == 403))
	{
		if (CCloudAuth::TryRefreshToken())
		{
			LogCloudSync(_T("Cloud async action: token refreshed, retrying request"));
			client = CreateShortTimeoutHttpClient();
			if (client)
				res = client->Post(path, body, "application/json");
		}
		else
		{
			LogCloudSync(_T("Cloud async action: token expired and refresh failed, logging out"));
			CCloudAuth::Logout();
			CWnd* pMainWnd = AfxGetMainWnd();
			if (pMainWnd != nullptr)
			{
				::PostMessage(pMainWnd->GetSafeHwnd(), WM_CLOUD_AUTH_REQUIRED, 401, 0);
			}
		}
	}

	return res;
}

void CCloudSyncManager::TriggerSync()
{
	PushGroups();
	PushNewClips();
	PullChanges();
}

void CCloudSyncManager::ForceDownloadAll()
{
	LogCloudSync(_T("ForceDownloadAll: starting forced download from cloud..."));

	// Track in active thread counter so Stop() waits for completion
	EnterCriticalSection(&m_csSync);
	m_nActiveQuickSyncThreads++;
	LeaveCriticalSection(&m_csSync);

	InterlockedExchange(&m_forceOverrideLocal, 1);
	if (AfxBeginThread(ForceSyncThreadProc, this) == nullptr)
	{
		LogCloudSync(_T("ForceDownloadAll: failed to create thread"));
		EnterCriticalSection(&m_csSync);
		m_nActiveQuickSyncThreads--;
		LeaveCriticalSection(&m_csSync);
	}
}

void CCloudSyncManager::ForceUploadAll()
{
	LogCloudSync(_T("ForceUploadAll: starting forced upload to cloud..."));
	InterlockedExchange(&m_forceOverrideRemote, 1);
	TriggerQuickSync();
}

UINT CCloudSyncManager::ForceSyncThreadProc(LPVOID pParam)
{
	CCloudSyncManager* pThis = static_cast<CCloudSyncManager*>(pParam);
	if (!pThis)
		return 1;

	try
	{
		LogCloudSync(_T("ForceSyncThreadProc: running pull changes with override..."));
		pThis->PullGroups();
		pThis->PullChanges();
		LogCloudSync(_T("ForceSyncThreadProc: force download complete."));

		EnterCriticalSection(&pThis->m_csStatus);
		pThis->m_csSyncStatus = _T("");
		pThis->m_csLastError = _T("");
		pThis->m_lastSyncSuccessTime = time(nullptr);
		LeaveCriticalSection(&pThis->m_csStatus);
	}
	catch (...)
	{
		LogCloudSync(_T("ForceSyncThreadProc: exception caught, ensuring counter decrement."));
	}

	// Decrement active thread counter so Stop() can complete
	EnterCriticalSection(&pThis->m_csSync);
	pThis->m_nActiveQuickSyncThreads--;
	LeaveCriticalSection(&pThis->m_csSync);

	return 0;
}

BOOL CCloudSyncManager::IsLoggedIn() const
{
	return CCloudAuth::IsLoggedIn();
}

BOOL CCloudSyncManager::IsEncryptionEnabled() const
{
	EnterCriticalSection(&m_csSync);
	BOOL bRet = m_cryptoInitialized;
	LeaveCriticalSection(&m_csSync);
	return bRet;
}

CString CCloudSyncManager::GetSyncStatus() const
{
	EnterCriticalSection(&m_csStatus);
	CString ret = m_csSyncStatus;
	LeaveCriticalSection(&m_csStatus);
	return ret;
}

CString CCloudSyncManager::GetLastError() const
{
	EnterCriticalSection(&m_csStatus);
	CString ret = m_csLastError;
	LeaveCriticalSection(&m_csStatus);
	return ret;
}

time_t CCloudSyncManager::GetLastSyncSuccessTime() const
{
	EnterCriticalSection(&m_csStatus);
	time_t ret = m_lastSyncSuccessTime;
	LeaveCriticalSection(&m_csStatus);
	return ret;
}

BOOL CCloudSyncManager::HasSyncedBefore() const
{
	EnterCriticalSection(&m_csStatus);
	BOOL ret = (m_lastSyncSuccessTime > 0);
	LeaveCriticalSection(&m_csStatus);
	return ret;
}

// ---------------------------------------------------------------------------
// InitializeEncryption
// ---------------------------------------------------------------------------
BOOL CCloudSyncManager::InitializeEncryption()
{
	try
	{
		// Read the stored AES key from registry (stored as base64)
		CString csKeyB64 = CGetSetOptions::GetCloudEncryptionKey();
		if (csKeyB64.IsEmpty())
		{
			LogCloudSync(_T("No encryption key found in settings."));
			return FALSE;
		}

		// Decode base64 key
		CT2A keyB64A(csKeyB64, CP_UTF8);
		std::vector<BYTE> key = CCloudCrypto::Base64Decode(CStringA(keyB64A));
		if (key.size() != 32)
		{
			LogCloudSync(_T("Invalid encryption key size."));
			return FALSE;
		}

		if (CCloudCrypto::Initialize(key))
		{
			EnterCriticalSection(&m_csSync);
			m_cryptoInitialized = TRUE;
			LeaveCriticalSection(&m_csSync);
			LogCloudSync(_T("Encryption initialized successfully."));
			return TRUE;
		}

		LogCloudSync(_T("CCloudCrypto::Initialize failed."));
		return FALSE;
	}
	catch (...)
	{
		LogCloudSync(_T("Exception in InitializeEncryption."));
		return FALSE;
	}
}

// ---------------------------------------------------------------------------
// EncryptClipFormats
// ---------------------------------------------------------------------------
BOOL CCloudSyncManager::EncryptClipFormats(nlohmann::json& formats)
{
	EnterCriticalSection(&m_csSync);
	BOOL bInitialized = m_cryptoInitialized;
	LeaveCriticalSection(&m_csSync);
	if (!bInitialized)
		return FALSE;

	try
	{
		for (auto& format : formats)
		{
			if (format.contains("data") && format["data"].is_string())
			{
				int formatType = format.value("format_type", 0);

				// CF_HDROP (format_type=15): NEVER encrypt, only sync path metadata
				// The actual file contents are NOT synced - only file paths
				if (formatType == CF_HDROP)
				{
					// Mark as file reference only, no encryption needed
					format["is_file_ref"] = true;
					continue;
				}

				std::string plainData = format["data"].get<std::string>();
				CStringA plain(plainData.c_str());
				CStringA encrypted = CCloudCrypto::Encrypt(plain);
				if (encrypted.IsEmpty())
				{
					LogCloudSync("Failed to encrypt format data.");
					return FALSE;
				}
				format["data"] = encrypted.GetString();
				format["encrypted"] = true;
			}
		}
		return TRUE;
	}
	catch (...)
	{
		LogCloudSync("Exception in EncryptClipFormats.");
		return FALSE;
	}
}

// ---------------------------------------------------------------------------
// DecryptClipFormats
// ---------------------------------------------------------------------------
BOOL CCloudSyncManager::DecryptClipFormats(nlohmann::json& formats)
{
	EnterCriticalSection(&m_csSync);
	BOOL bInitialized = m_cryptoInitialized;
	LeaveCriticalSection(&m_csSync);
	if (!bInitialized)
		return FALSE;

	try
	{
		for (auto& format : formats)
		{
			if (format.contains("data") && format["data"].is_string())
			{
				int formatType = format.value("format_type", 0);

				// CF_HDROP: skip decryption - file paths are stored as plain text
				if (formatType == CF_HDROP || format.value("is_file_ref", false))
				{
					continue;
				}

				// Only decrypt if marked as encrypted
				if (format.contains("encrypted") && format["encrypted"].get<bool>())
				{
					std::string encryptedData = format["data"].get<std::string>();
					CStringA encrypted(encryptedData.c_str());
					bool bDecryptOk = false;
					CStringA decrypted = CCloudCrypto::Decrypt(encrypted, &bDecryptOk);
					if (!bDecryptOk)
					{
						LogCloudSync("Failed to decrypt format data.");
						return FALSE;
					}
					format["data"] = decrypted.GetString();
					format["encrypted"] = false;
				}
			}
		}
		return TRUE;
	}
	catch (...)
	{
		LogCloudSync("Exception in DecryptClipFormats.");
		return FALSE;
	}
}

BOOL CCloudSyncManager::CheckAndNotifyEncryptionChange()
{
	if (!CGetSetOptions::GetCloudSyncEncryptionEnabled())
		return FALSE;

	try
	{
		EnsureHttpClient();

		// Copy the client under the lock, then perform network I/O without
		// holding it (a slow request must not block other sync operations).
		std::shared_ptr<httplib::Client> client;
		EnterCriticalSection(&m_csHttpClient);
		client = m_httpClient;
		LeaveCriticalSection(&m_csHttpClient);
		auto res = client ? client->Get("/api/v1/encryption/salt") : httplib::Result();
		if (!res || res->status != 200)
			return FALSE;

		auto responseJson = json::parse(res->body);
		if (!responseJson.contains("data") || !responseJson["data"].contains("salt"))
			return FALSE;

		CString serverSalt(responseJson["data"]["salt"].get<std::string>().c_str());
		CString localSalt = CGetSetOptions::GetCloudEncryptionSalt();

		if (serverSalt != localSalt)
		{
			LogCloudSync(_T("CheckAndNotifyEncryptionChange: salt changed, notifying user."));
			CWnd* pMainWnd = AfxGetMainWnd();
			if (pMainWnd != nullptr)
			{
				::PostMessage(pMainWnd->GetSafeHwnd(), WM_CLOUD_AUTH_REQUIRED, 998, 0);
			}
			return TRUE;
		}
	}
	catch (...)
	{
		LogCloudSync(_T("CheckAndNotifyEncryptionChange: unexpected error"));
	}
	return FALSE;
}

UINT CCloudSyncManager::SyncThreadProc(LPVOID pParam)
{
	CCloudSyncManager* pThis = static_cast<CCloudSyncManager*>(pParam);
	if (pThis == nullptr || pThis->m_hStopEvent == nullptr)
	{
		return 1;
	}

	LogCloudSync(_T("Background sync thread started."));

	while (true)
	{
		// Snapshot the wait handles each iteration (not once at thread start):
		// m_hWsTrigger can be closed and recreated by Initialize() during
		// re-init (only after this thread has exited), and a stale handle
		// would otherwise turn the wait into WAIT_FAILED forever.
		HANDLE waitHandles[2] = { pThis->m_hStopEvent, pThis->m_hWsTrigger };

		// Read settings each iteration (allows live config change)
		BOOL bPeriodicSync = CGetSetOptions::GetCloudPeriodicSync();
		int nInterval = CGetSetOptions::GetCloudSyncInterval();
		DWORD dwTimeout = bPeriodicSync ? (DWORD)(nInterval * 1000) : INFINITE;

		// Wait for stop event, WS trigger, or sync interval timeout
		DWORD dwResult = WaitForMultipleObjects(2, waitHandles, FALSE, dwTimeout);
		if (dwResult == WAIT_OBJECT_0 || dwResult == WAIT_FAILED)
		{
			// Stop event was signaled, or the handles are gone because the
			// manager tore down around us — either way, exit. (WAIT_FAILED
			// must never fall through into a sync cycle: that was the dual
			// sync-thread bug.)
			break;
		}

		if (dwResult == WAIT_OBJECT_0 + 1)
		{
			// WS trigger was signaled — reset for next time
			ResetEvent(pThis->m_hWsTrigger);
			LogCloudSync(_T("Sync triggered by WebSocket event."));
		}

		// If periodic sync is off and this was a timeout (not WS trigger), skip
		if (!bPeriodicSync && dwResult == WAIT_TIMEOUT)
			continue;

		EnterCriticalSection(&pThis->m_csStatus);
		pThis->m_csSyncStatus = _T("Syncing...");
		LeaveCriticalSection(&pThis->m_csStatus);

		try
		{
			pThis->CheckAndNotifyEncryptionChange();

			// Check stop event between each operation so the thread responds
			// promptly to Stop() instead of being blocked in a long HTTP call
			if (WaitForSingleObject(pThis->m_hStopEvent, 0) == WAIT_OBJECT_0) break;

			// Push groups first (so group_id mappings exist before clip push)
			pThis->PushGroups();

			if (WaitForSingleObject(pThis->m_hStopEvent, 0) == WAIT_OBJECT_0) break;
			if (!pThis->PushNewClips())
			{
				// Push failed (e.g. auth expired / network error).
				// Skip pull this cycle: pulling with a stale/invalid credential is
				// pointless and would spam an error dialog every cycle.
				LogCloudSync(_T("Sync: push failed, skipping pull this cycle"));
				EnterCriticalSection(&pThis->m_csStatus);
				pThis->m_csSyncStatus = _T("Error");
				pThis->m_csLastError = _T("Push failed - skipping pull this cycle");
				LeaveCriticalSection(&pThis->m_csStatus);
				continue;
			}

			if (WaitForSingleObject(pThis->m_hStopEvent, 0) == WAIT_OBJECT_0) break;

			// Pull groups first so group_id mappings exist before clip import
			pThis->PullGroups();

			if (WaitForSingleObject(pThis->m_hStopEvent, 0) == WAIT_OBJECT_0) break;
			// Then pull changes (clips can now resolve group_id to local parentId)
			pThis->PullChanges();

			// Only update status if we haven't been asked to stop
			if (WaitForSingleObject(pThis->m_hStopEvent, 0) != WAIT_OBJECT_0)
			{
				EnterCriticalSection(&pThis->m_csStatus);
				pThis->m_csSyncStatus = _T("");
				pThis->m_csLastError = _T("");
				pThis->m_lastSyncSuccessTime = time(nullptr);
				LeaveCriticalSection(&pThis->m_csStatus);
			}
		}
		catch (const std::exception& e)
		{
			CString err;
			err.Format(_T("Sync error: %hs"), e.what());
			LogCloudSync(err);
			EnterCriticalSection(&pThis->m_csStatus);
			pThis->m_csSyncStatus = _T("Error");
			pThis->m_csLastError = err;
			LeaveCriticalSection(&pThis->m_csStatus);
		}
		catch (...)
		{
			LogCloudSync(_T("Sync unknown error"));
			EnterCriticalSection(&pThis->m_csStatus);
			pThis->m_csSyncStatus = _T("Error");
			pThis->m_csLastError = _T("Unknown sync error");
			LeaveCriticalSection(&pThis->m_csStatus);
		}
	}

	LogCloudSync(_T("Background sync thread exiting."));
	return 0;
}

BOOL CCloudSyncManager::PushNewClips(BOOL bForce)
{
	BOOL bFirstPush = !CGetSetOptions::GetCloudInitialPushDone();

	// 原子守卫：防止并发首推（SyncThreadProc 和 QuickSyncThreadProc 同时进入）
	if (bFirstPush)
	{
		if (InterlockedExchange(&m_bFirstPushInProgress, 1) == 1)
		{
			LogCloudSync(_T("PushNewClips: first push already in progress, skipping concurrent attempt"));
			return TRUE;
		}
	}

	BOOL bResult = FALSE;
	try
	{
		if (bForce)
			LogCloudSync(_T("PushNewClips: FORCE mode - pushing ALL local clips..."));
		else
			LogCloudSync(_T("PushNewClips: checking for new/modified clips since last sync..."));

		time_t lastPush;
		time_t lastSync;
		EnterCriticalSection(&m_csSync);
		lastPush = m_lastPushTime;
		lastSync = m_lastSyncTime;
		LeaveCriticalSection(&m_csSync);

		int offset = bFirstPush ? (int)CGetSetOptions::GetCloudInitialPushOffset() : 0;

		time_t pushStart = time(nullptr);

		time_t baseline = 0;
		if (bFirstPush && !bForce)
		{
			baseline = GetMaxLocalClipModifiedDate();
		}

		time_t sinceTime;
		time_t upperBound;
		if (bForce)
		{
			sinceTime = 0;
			upperBound = 0;
		}
		else if (bFirstPush)
		{
			sinceTime = 0;
			upperBound = (baseline > 0) ? baseline : 0;
		}
		else
		{
			sinceTime = lastPush;
			upperBound = 0;
		}

		bool hasMore = true;
		do
		{
			json page;
			bool pageHasMore = false;
			if (!GetLocalClipsSince(sinceTime, upperBound, offset, CLOUD_PUSH_BATCH_SIZE, page, pageHasMore))
			{
				LogCloudSync(_T("PushNewClips: failed to enumerate local clips."));
				EnterCriticalSection(&m_csStatus);
				m_csLastError = _T("Push: failed to enumerate local clips");
				LeaveCriticalSection(&m_csStatus);
				bResult = FALSE; goto cleanup;
			}

			hasMore = pageHasMore;

			if (page.empty())
			{
				break;
			}

			json syncReq;
			if (sinceTime > 0)
			{
				SYSTEMTIME st;
				FILETIME ft;
				ULARGE_INTEGER uli;
				uli.QuadPart = ((ULONGLONG)sinceTime * 10000000ULL) + FILETIME_EPOCH_OFFSET;
				ft.dwLowDateTime = uli.LowPart;
				ft.dwHighDateTime = uli.HighPart;
				FileTimeToSystemTime(&ft, &st);
				char timeBuf[32];
				sprintf_s(timeBuf, "%04hd-%02hd-%02hdT%02hd:%02hd:%02hdZ",
				          st.wYear, st.wMonth, st.wDay,
				          st.wHour, st.wMinute, st.wSecond);
				syncReq["since"] = std::string(timeBuf);
			}
			else
			{
				syncReq["since"] = "1970-01-01T00:00:00Z";
			}

			syncReq["device_id"] = std::string(m_deviceId);
			if (bForce)
				syncReq["force"] = true;
			syncReq["push_clips"] = page;

			EnsureHttpClient();

			std::string bodyStr = syncReq.dump();
			// Copy the client under the lock, then perform network I/O without
			// holding it (a slow request must not block other sync operations).
			std::shared_ptr<httplib::Client> client;
			EnterCriticalSection(&m_csHttpClient);
			client = m_httpClient;
			LeaveCriticalSection(&m_csHttpClient);
			auto res = client ? client->Post("/api/v1/clips/sync", bodyStr, "application/json") : httplib::Result();
			if (!res)
			{
				LogCloudSync(_T("PushNewClips: failed to connect to server"));
				EnterCriticalSection(&m_csStatus);
				m_csLastError = _T("Push: failed to connect to server");
				LeaveCriticalSection(&m_csStatus);
				bResult = FALSE; goto cleanup;
			}

			if (res->status == 401 || res->status == 403)
			{
				// Access tokens are short-lived: try the refresh token before
				// bothering the user. On success the stored credential is replaced,
				// so EnsureHttpClient rebuilds the client with it on the next cycle.
				if (CCloudAuth::TryRefreshToken())
				{
					LogCloudSync(_T("PushNewClips: access token refreshed, resuming on next sync."));
					EnterCriticalSection(&m_csStatus);
					m_csLastError = _T("Push: token refreshed");
					LeaveCriticalSection(&m_csStatus);
					bResult = FALSE; goto cleanup;
				}

				LogCloudSync(_T("PushNewClips: token expired or invalid, clearing token for re-auth."));
				EnterCriticalSection(&m_csStatus);
				m_csLastError = _T("Push: authentication failed");
				LeaveCriticalSection(&m_csStatus);
				CCloudAuth::Logout();
				CWnd* pMainWnd = AfxGetMainWnd();
				if (pMainWnd != nullptr)
					::PostMessage(pMainWnd->GetSafeHwnd(), WM_CLOUD_AUTH_REQUIRED, 401, 0);
				LogCloudSync(_T("PushNewClips: posted WM_CLOUD_AUTH_REQUIRED message to main window"));
				bResult = FALSE; goto cleanup;
			}

			if (res->status != 200)
			{
				CString err;
				err.Format(_T("PushNewClips: server returned HTTP %d"), res->status);
				LogCloudSync(err);
				EnterCriticalSection(&m_csStatus);
				m_csLastError = err;
				LeaveCriticalSection(&m_csStatus);
				bResult = FALSE; goto cleanup;
			}

			try
			{
				json responseJson = json::parse(res->body);
				if (responseJson.contains("code") && responseJson["code"].get<int>() != 0)
				{
					CString msg;
					msg.Format(_T("PushNewClips: server error code %d"), responseJson["code"].get<int>());
					LogCloudSync(msg);
					EnterCriticalSection(&m_csStatus);
					m_csLastError = msg;
					LeaveCriticalSection(&m_csStatus);
					bResult = FALSE; goto cleanup;
				}
				const json* dataNode = nullptr;
				if (responseJson.contains("data") && responseJson["data"].is_object())
					dataNode = &responseJson["data"];
				else
					dataNode = &responseJson;
				int syncedCount = dataNode->value("updated_count", 0);
				int skippedCount = dataNode->value("skipped_count", 0);
				CString msg;
				msg.Format(_T("PushNewClips: %d clips synced, %d skipped (CRC duplicates)"), syncedCount, skippedCount);
				LogCloudSync(msg);
			}
			catch (const json::parse_error& e)
			{
				CString err;
				err.Format(_T("PushNewClips: JSON parse error: %hs"), e.what());
				LogCloudSync(err);
				EnterCriticalSection(&m_csStatus);
				m_csLastError = err;
				LeaveCriticalSection(&m_csStatus);
				bResult = FALSE; goto cleanup;
			}

			offset += (int)page.size();
			if (bFirstPush)
				CGetSetOptions::SetCloudInitialPushOffset(offset);

		} while (hasMore);

		EnterCriticalSection(&m_csSync);
		if (bFirstPush)
		{
			m_lastPushTime = (baseline > 0) ? baseline : pushStart;
		}
		else
		{
			m_lastPushTime = pushStart;
		}
		CGetSetOptions::SetCloudLastPushTime((__int64)m_lastPushTime);
		LeaveCriticalSection(&m_csSync);

		if (bFirstPush && !hasMore)
		{
			CGetSetOptions::SetCloudInitialPushDone(TRUE);
			CGetSetOptions::SetCloudInitialPushOffset(0);
		}

		bResult = TRUE; goto cleanup;
	}
	catch (const std::exception& e)
	{
		CString err;
		err.Format(_T("PushNewClips error: %hs"), e.what());
		LogCloudSync(err);
		EnterCriticalSection(&m_csStatus);
		m_csLastError = err;
		LeaveCriticalSection(&m_csStatus);
		bResult = FALSE;
	}
	catch (...)
	{
		LogCloudSync(_T("PushNewClips: unknown error"));
		EnterCriticalSection(&m_csStatus);
		m_csLastError = _T("Push: unknown error");
		LeaveCriticalSection(&m_csStatus);
		bResult = FALSE;
	}

cleanup:
	if (bFirstPush)
		InterlockedExchange(&m_bFirstPushInProgress, 0);
	return bResult;
}

// ---------------------------------------------------------------------------
// ExtractFilePathsFromHDROP: extract file paths from CF_HDROP format data
// The CF_HDROP data contains null-separated file paths, double-null terminated
// ---------------------------------------------------------------------------
nlohmann::json CCloudSyncManager::ExtractFilePathsFromHDROP(const nlohmann::json& hdropFormat)
{
	nlohmann::json paths = nlohmann::json::array();

	if (!hdropFormat.contains("data") || !hdropFormat["data"].is_string())
	{
		return paths;
	}

	try
	{
		std::string dataStr = hdropFormat["data"].get<std::string>();

		// CF_HDROP data is stored base64-encoded by LoadClipFormats.
		// Decode it first, then parse the embedded DROPFILES structure.
		std::vector<BYTE> raw;
		const bool bIsBase64 = hdropFormat.value("encoding", "") == "base64";
		if (bIsBase64)
		{
			raw = CCloudCrypto::Base64Decode(CStringA(dataStr.c_str()));
		}
		else
		{
			raw.assign(dataStr.begin(), dataStr.end());
		}

		// DROPFILES structure is 20 bytes:
		//   DWORD pFiles (offset->first file path), POINT pt, BOOL fNC, BOOL fWide
		if (raw.size() < 20)
		{
			LogCloudSync(_T("ExtractFilePathsFromHDROP: data too small to be a DROPFILES structure"));
			return paths;
		}

		DWORD offset = 0;
		BOOL fWide = FALSE;
		memcpy(&offset, raw.data(), sizeof(offset));
		memcpy(&fWide, raw.data() + 16, sizeof(fWide));

		if (offset < 20 || offset >= raw.size())
		{
			LogCloudSync(_T("ExtractFilePathsFromHDROP: invalid file list offset"));
			return paths;
		}

		if (fWide)
		{
			// Paths are UTF-16LE, NUL-separated, double-NUL terminated
			const wchar_t* pPaths = reinterpret_cast<const wchar_t*>(raw.data() + offset);
			const size_t maxChars = (raw.size() - offset) / sizeof(wchar_t);
			size_t i = 0;
			while (i < maxChars)
			{
				while (i < maxChars && pPaths[i] == L'\0')
					i++;
				if (i >= maxChars)
					break;
				size_t start = i;
				while (i < maxChars && pPaths[i] != L'\0')
					i++;
				if (i > start)
				{
					CStringW widePath(pPaths + start, (int)(i - start));
					CT2A utf8Path(widePath, CP_UTF8);
					paths.push_back(std::string(utf8Path.m_psz));
				}
			}
		}
		else
		{
			// Paths are ANSI, NUL-separated, double-NUL terminated
			const char* pPaths = reinterpret_cast<const char*>(raw.data() + offset);
			const size_t maxBytes = raw.size() - offset;
			size_t i = 0;
			while (i < maxBytes)
			{
				while (i < maxBytes && pPaths[i] == '\0')
					i++;
				if (i >= maxBytes)
					break;
				size_t start = i;
				while (i < maxBytes && pPaths[i] != '\0')
					i++;
				if (i > start)
				{
					CStringA ansiPath(pPaths + start, (int)(i - start));
					// Convert ANSI path to UTF-8 for JSON compatibility
					int nWide = MultiByteToWideChar(CP_ACP, 0, ansiPath, ansiPath.GetLength(), nullptr, 0);
					if (nWide > 0)
					{
						std::wstring widePath(nWide, L'\0');
						MultiByteToWideChar(CP_ACP, 0, ansiPath, ansiPath.GetLength(), &widePath[0], nWide);
						CT2A utf8Path(widePath.c_str(), CP_UTF8);
						paths.push_back(std::string(utf8Path.m_psz));
					}
				}
			}
		}
	}
	catch (...)
	{
		LogCloudSync(_T("ExtractFilePathsFromHDROP: unexpected error"));
	}
	return paths;
}

// ---------------------------------------------------------------------------
// FilterHDROPForSync: replace CF_HDROP format with path-only metadata
// This ensures file contents are NEVER synced, only file paths
// ---------------------------------------------------------------------------
BOOL CCloudSyncManager::FilterHDROPForSync(nlohmann::json& formats)
{
	BOOL bFound = FALSE;
	try
	{
		for (auto& format : formats)
		{
			int formatType = format.value("format_type", 0);
			if (formatType == CF_HDROP)
			{
				// Extract file paths
				nlohmann::json filePaths = ExtractFilePathsFromHDROP(format);

				// Replace the format data with path metadata only
				nlohmann::json pathMeta;
				pathMeta["type"] = "file_paths";
				pathMeta["paths"] = filePaths;
				pathMeta["count"] = filePaths.size();

				// Store as JSON string instead of binary data
				format["data"] = pathMeta.dump();
				// JSON text is the content layer itself: exactly one base64 layer
				// was stripped by the pull side before reaching here.
				format["encoding"] = "text";
				format["is_file_ref"] = true;
				format["encrypted"] = false; // Never encrypt file paths

				CString msg;
				msg.Format(_T("CF_HDROP filtered: %d file paths (contents NOT synced)"), (int)filePaths.size());
				LogCloudSync(msg);

				bFound = TRUE;
				break;
			}
		}
	}
	catch (const std::exception& e)
	{
		CString err;
		err.Format(_T("FilterHDROPForSync error: %hs"), e.what());
		LogCloudSync(err);
	}
	catch (...)
	{
		LogCloudSync(_T("FilterHDROPForSync: unknown error"));
	}

	return bFound;
}

void CCloudSyncManager::PullChanges()
{
	try
	{
		LogCloudSync(_T("PullChanges: checking for changes from other devices..."));

		// Build since timestamp as RFC3339 (thread-safe read)
		time_t lastSync;
		EnterCriticalSection(&m_csSync);
		lastSync = m_lastSyncTime;
		LeaveCriticalSection(&m_csSync);

		CStringA sinceStr;
		if (lastSync > 0)
		{
			struct tm gmtm;
			gmtime_s(&gmtm, &lastSync);
			char timeBuf[32];
			strftime(timeBuf, sizeof(timeBuf), "%Y-%m-%dT%H:%M:%SZ", &gmtm);
			sinceStr = CStringA(timeBuf);
		}
		else
		{
			sinceStr = "1970-01-01T00:00:00Z";
		}

		// Use GET /clips/changes for pull-only (server has a dedicated pull endpoint)
		EnsureHttpClient();

		bool hasMore = false;
		int pullPage = 1; // server pages are 1-based; keep `since` fixed and page through
		int pageCount = 0;
		// Cursor is advanced only after ALL pages complete (see below): pages
		// share one `since` snapshot, so persisting a per-page cursor and then
		// aborting mid-cycle would skip the unfetched pages forever.
		time_t lastPageTime = 0;
		bool bAnyPageData = false;
		do
		{
			// GET /api/v1/clips/changes?since=...&page=...
			CStringA path;
		path.Format("/api/v1/clips/changes?since=%s&page=%d", (LPCSTR)sinceStr, pullPage);
		// Copy the client under the lock, then perform network I/O without
		// holding it (a slow request must not block other sync operations).
		std::shared_ptr<httplib::Client> client;
		EnterCriticalSection(&m_csHttpClient);
		client = m_httpClient;
		LeaveCriticalSection(&m_csHttpClient);
		auto res = client ? client->Get(path.GetString()) : httplib::Result();
		if (!res)
		{
			LogCloudSync(_T("PullChanges: failed to connect to server"));
			EnterCriticalSection(&m_csStatus);
			m_csLastError = _T("Pull: failed to connect to server");
			LeaveCriticalSection(&m_csStatus);
			return;
		}

		// Handle authentication errors (401/403) - trigger re-auth flow
		if (res->status == 401 || res->status == 403)
		{
			// Try the refresh token first: the access token expires on a schedule,
			// so this is the normal path rather than an error worth showing.
			if (CCloudAuth::TryRefreshToken())
			{
				LogCloudSync(_T("PullChanges: access token refreshed, resuming on next sync."));
				EnterCriticalSection(&m_csStatus);
				m_csLastError = _T("Pull: token refreshed");
				LeaveCriticalSection(&m_csStatus);
				return;
			}

			LogCloudSync(_T("PullChanges: token expired or invalid, clearing token for re-auth."));
			EnterCriticalSection(&m_csStatus);
			m_csLastError = _T("Pull: authentication failed");
			LeaveCriticalSection(&m_csStatus);
			
			// Clear stored credentials
			CCloudAuth::Logout();
			
			// Notify user via main window (post message to avoid blocking sync thread)
			CWnd* pMainWnd = AfxGetMainWnd();
			if (pMainWnd != nullptr)
			{
				// Post custom message with 401 status code
				::PostMessage(pMainWnd->GetSafeHwnd(), WM_CLOUD_AUTH_REQUIRED, 401, 0);
			}
			
			LogCloudSync(_T("PullChanges: posted WM_CLOUD_AUTH_REQUIRED message to main window"));
			return;
		}

		if (res->status != 200)
		{
			CString err;
			err.Format(_T("PullChanges: server returned HTTP %d"), res->status);
			LogCloudSync(err);
			EnterCriticalSection(&m_csStatus);
			m_csLastError = err;
			LeaveCriticalSection(&m_csStatus);
			return;
		}

		// Parse response
		try
		{
			json responseJson = json::parse(res->body);

			// Server wraps response in { code: 0, data: { clips, server_time, has_more, deleted_ids } }
			if (responseJson.contains("code") && responseJson["code"].get<int>() != 0)
			{
				CString msg;
				msg.Format(_T("PullChanges: server error code %d"), responseJson["code"].get<int>());
				LogCloudSync(msg);
				EnterCriticalSection(&m_csStatus);
				m_csLastError = msg;
				LeaveCriticalSection(&m_csStatus);
				return;
			}

			// Extract from data envelope
			const json* dataNode = nullptr;
			if (responseJson.contains("data") && responseJson["data"].is_object())
			{
				dataNode = &responseJson["data"];
			}
			else
			{
				dataNode = &responseJson; // Fallback
			}

			// Check for new clips (server uses "clips" for GET /changes endpoint)
			const json* clipsNode = nullptr;
			if (dataNode->contains("new_clips"))
			{
				clipsNode = &(*dataNode)["new_clips"];  // POST /sync response
			}
			else if (dataNode->contains("clips"))
			{
				clipsNode = &(*dataNode)["clips"];      // GET /changes response
			}

			const json* deletedNode = nullptr;
			if (dataNode->contains("deleted_ids"))
			{
				deletedNode = &(*dataNode)["deleted_ids"];
			}

			bool hasClips = (clipsNode && !clipsNode->empty());
			bool hasDeletions = (deletedNode && !deletedNode->empty());

			if (!hasClips && !hasDeletions)
			{
				LogCloudSync(_T("PullChanges: no new clips or deletions from other devices"));
				hasMore = false;
			}

			// Process each new clip
			int mergedCount = 0;
			int decryptFailedCount = 0;
			BOOL bForce = FALSE;
			if (hasClips)
			{
				// Read force-override-local flag once for all clips in this pull cycle
				bForce = InterlockedExchange(&m_forceOverrideLocal, 0) == 1;

				for (auto clip : *clipsNode)
				{
					// Decrypt formats if encryption is enabled
					json formats = clip.contains("formats") ? clip["formats"] : json::array();
					EnterCriticalSection(&m_csSync);
					BOOL bCryptoInit = m_cryptoInitialized;
					LeaveCriticalSection(&m_csSync);
					if (bCryptoInit && !formats.empty())
					{
						if (!DecryptClipFormats(formats))
						{
							CString msg;
							msg.Format(_T("PullChanges: decryption failed for clip, skipping"));
							LogCloudSync(msg);
							decryptFailedCount++;
							continue;
						}
						// H1 FIX: Write decrypted formats back to clip (DecryptClipFormats received a copy)
						clip["formats"] = formats;
					}

					// Merge clip into local database with LWW conflict resolution
					int newId = MergeRemoteClipToLocal(clip, bForce);
					if (newId > 0)
					{
						mergedCount++;
					}
				}
			}

			// Process deleted clips (M1: use mapping table for string IDs)
			int deletedCount = 0;
			if (hasDeletions)
			{
				for (const auto& deletedIdVal : *deletedNode)
				{
					std::string idStr = deletedIdVal.get<std::string>();

					// Look up local ID via mapping table (supports string UUIDs)
					int localId = GetLocalIdByRemoteId(idStr);

					if (localId > 0)
					{
						if (DeleteLocalClip(localId))
						{
							deletedCount++;
							CString msg;
							msg.Format(_T("PullChanges: deleted local clip %d (remote %hs)"), localId, idStr.c_str());
							LogCloudSync(msg);
						}
					}
					else
					{
						CString msg;
						msg.Format(_T("PullChanges: clip %hs not found in mapping table, skip delete"), idStr.c_str());
						LogCloudSync(msg);
					}
				}
			}

			// Process dont_sync_ids: mark locally but keep content
			if (dataNode->contains("dont_sync_ids") && !(*dataNode)["dont_sync_ids"].is_null())
			{
				auto& dontSyncIds = (*dataNode)["dont_sync_ids"];
				for (const auto& idVal : dontSyncIds)
				{
					std::string idStr = idVal.get<std::string>();
					int localId = GetLocalIdByRemoteId(idStr);
					if (localId > 0)
					{
						CSingleLock lockDb(&theApp.m_csDb, TRUE);
						CString csSQL;
						csSQL.Format(_T("UPDATE Main SET lDontSync = 1 WHERE lID = %d"), localId);
						theApp.m_db.execDML(csSQL);
						CString msg;
						msg.Format(_T("PullChanges: marked clip as dont_sync (local %d, remote %hs)"), localId, idStr.c_str());
						LogCloudSync(msg);
					}
				}
			}

			// Update last sync time from server's sync_time (or use current time as fallback)
			time_t newSyncTime = time(nullptr);
			if (dataNode->contains("server_time"))
			{
				std::string serverTimeStr = (*dataNode)["server_time"].get<std::string>();
				SYSTEMTIME st = {};
				if (sscanf_s(serverTimeStr.c_str(), "%04hd-%02hd-%02hdT%02hd:%02hd:%02hdZ",
					&st.wYear, &st.wMonth, &st.wDay,
					&st.wHour, &st.wMinute, &st.wSecond) == 6)
				{
					FILETIME ft;
					SystemTimeToFileTime(&st, &ft);
					ULARGE_INTEGER uli;
					uli.LowPart = ft.dwLowDateTime;
					uli.HighPart = ft.dwHighDateTime;
					newSyncTime = static_cast<time_t>((uli.QuadPart - FILETIME_EPOCH_OFFSET) / 10000000ULL);
				}
			}
			else if (dataNode->contains("sync_time"))
			{
				std::string syncTimeStr = (*dataNode)["sync_time"].get<std::string>();
				SYSTEMTIME st = {};
				if (sscanf_s(syncTimeStr.c_str(), "%04hd-%02hd-%02hdT%02hd:%02hd:%02hdZ",
					&st.wYear, &st.wMonth, &st.wDay,
					&st.wHour, &st.wMinute, &st.wSecond) == 6)
				{
					FILETIME ft;
					SystemTimeToFileTime(&st, &ft);
					ULARGE_INTEGER uli;
					uli.LowPart = ft.dwLowDateTime;
					uli.HighPart = ft.dwHighDateTime;
					newSyncTime = static_cast<time_t>((uli.QuadPart - FILETIME_EPOCH_OFFSET) / 10000000ULL);
				}
			}

			// Remember the newest page time, but do NOT persist the cursor yet:
			// it is written once the whole page cycle completes (after the
			// loop). Persisting per page would lose unfetched pages if the
			// cycle aborts early. Recording per page still prevents infinite
			// re-download when key mismatch makes all clips fail decrypt,
			// because a completed cycle always advances.
			if (hasClips || hasDeletions)
			{
				lastPageTime = newSyncTime;
				bAnyPageData = true;
			}

			CString msg;
			if (decryptFailedCount > 0)
			{
				msg.Format(_T("PullChanges: %d clips received, %d merged, %d deletions, %d decrypt failures"),
					hasClips ? (int)clipsNode->size() : 0, mergedCount, deletedCount, decryptFailedCount);
			}
			else if (deletedCount > 0)
			{
				msg.Format(_T("PullChanges: received %d clips (%d merged), %d deletions"),
					hasClips ? (int)clipsNode->size() : 0, mergedCount, deletedCount);
			}
			else
			{
				msg.Format(_T("PullChanges: received %d clips, %d merged to local DB"),
					hasClips ? (int)clipsNode->size() : 0, mergedCount);
			}
			LogCloudSync(msg);

			// Check has_more/next_page for pagination.
			// The server paginates by offset: keep `since` fixed and fetch the
			// next page. Advancing `since` to server_time here would permanently
			// skip the rest of a same-second tie group, because the server
			// filters with updated_at > since.
			hasMore = dataNode->value("has_more", false);
			if (hasMore)
			{
				int nextPage = dataNode->value("next_page", 0);
				if (nextPage > pullPage)
				{
					pullPage = nextPage;
					if (++pageCount > 200)
					{
						LogCloudSync(_T("PullChanges: page cap reached, stopping pagination"));
						hasMore = false;
					}
				}
				else if (dataNode->contains("server_time"))
				{
					// Fallback for servers without next_page support
					sinceStr = CStringA((*dataNode)["server_time"].get<std::string>().c_str());
				}
				else if (dataNode->contains("sync_time"))
				{
					sinceStr = CStringA((*dataNode)["sync_time"].get<std::string>().c_str());
				}
				else
				{
					hasMore = false;
				}
			}
		}
		catch (const json::parse_error& e)
		{
			CString err;
			err.Format(_T("PullChanges: JSON parse error: %hs"), e.what());
			LogCloudSync(err);
			EnterCriticalSection(&m_csStatus);
			m_csLastError = err;
			LeaveCriticalSection(&m_csStatus);
			hasMore = false;
		}
		} while (hasMore);

		// All pages fetched: advance the cursor once. A mid-cycle abort
		// (network error, auth failure, corrupt page) leaves the cursor
		// untouched so the next cycle re-pulls from the old snapshot
		// (merge is idempotent, so re-download is safe but loss is not).
		if (bAnyPageData)
		{
			EnterCriticalSection(&m_csSync);
			m_lastSyncTime = lastPageTime;
			LeaveCriticalSection(&m_csSync);
			CGetSetOptions::SetCloudLastSyncTime((__int64)lastPageTime);
		}
	}
	catch (const std::exception& e)
	{
		CString err;
		err.Format(_T("PullChanges error: %hs"), e.what());
		LogCloudSync(err);
		EnterCriticalSection(&m_csStatus);
		m_csLastError = err;
		LeaveCriticalSection(&m_csStatus);
	}
	catch (...)
	{
		LogCloudSync(_T("PullChanges: unknown error"));
		EnterCriticalSection(&m_csStatus);
		m_csLastError = _T("Pull: unknown error");
		LeaveCriticalSection(&m_csStatus);
	}
}

// ---------------------------------------------------------------------------
// GetMaxLocalClipModifiedDate: Get the maximum lModifiedDate from Main table
// Used for first-push baseline snapshot to avoid OFFSET skip due to inserts.
// ---------------------------------------------------------------------------
time_t CCloudSyncManager::GetMaxLocalClipModifiedDate() const
{
	CSingleLock lockDb(&theApp.m_csDb, TRUE);
	CString csSQL = _T("SELECT MAX(lModifiedDate) FROM Main WHERE bIsGroup = 0 AND lDontSync = 0");
	CppSQLite3Query q = theApp.m_db.execQuery(csSQL);
	if (q.eof() == false)
	{
		return (time_t)q.getInt64Field(0);
	}
	return 0;
}

// ---------------------------------------------------------------------------
// GetLocalClipsSince: Enumerate local clips modified since lastSyncTime
// Produces JSON matching server's PushClipItem schema:
//   { id, description, crc, group_id, short_cut, updated_at, formats: [{format_type, data}] }
// ---------------------------------------------------------------------------
BOOL CCloudSyncManager::GetLocalClipsSince(time_t sinceTime, time_t upperBound, int offset, int limit, nlohmann::json& clipsArray, bool& hasMore)
{
	clipsArray = nlohmann::json::array();
	hasMore = false;

	try
	{
		CString where;
		if (sinceTime > 0)
		{
			CString cond;
			cond.Format(_T("lModifiedDate > %lld"), sinceTime);
			where = cond;
		}
		if (upperBound > 0)
		{
			CString cond;
			cond.Format(_T("lModifiedDate <= %lld"), upperBound);
			if (!where.IsEmpty()) where += _T(" AND ");
			where += cond;
		}
		if (!where.IsEmpty())
		{
			CString tmp;
			tmp.Format(_T("WHERE %s AND "), (LPCTSTR)where);
			where = tmp;
		}
		else
		{
			where = _T("WHERE ");
		}

		CString csSQL;
		csSQL.Format(_T("SELECT lID, lDate, mText, CRC, bIsGroup, lParentID, ")
		             _T("clipOrder, clipGroupOrder, stickyClipOrder, lShortCut, globalShortCut, ")
		             _T("lDontAutoDelete, lDontSync, m_Description, lastPasteDate, lModifiedDate ")
		             _T("FROM Main %sbIsGroup = 0 AND lDontSync = 0 ")
		             _T("ORDER BY lModifiedDate DESC LIMIT %d OFFSET %d"),
		             (LPCTSTR)where, limit, offset);

		CSingleLock lockDb(&theApp.m_csDb, TRUE);
		CppSQLite3Query q = theApp.m_db.execQuery(csSQL);

		// Phase 1 (under the DB lock): read rows and their raw formats only.
		// Packing/encoding/encryption happen in phase 2 outside the lock so a
		// full page of AES-GCM work never blocks clipboard writers.
		struct PendingClip
		{
			int clipId = 0;
			json clipJson;
			json formatsArray;
		};
		std::vector<PendingClip> pending;
		pending.reserve(static_cast<size_t>(limit));

		int pageCount = 0;
		while (q.eof() == false)
		{
			int clipId = q.getIntField(_T("lID"));
			time_t lDate = (time_t)q.getInt64Field(_T("lDate"));
			CString desc = q.getStringField(_T("mText"));
			DWORD crc = (DWORD)q.getIntField(_T("CRC"));
			time_t modDate = (time_t)q.getInt64Field(_T("lModifiedDate"));

			json clipJson;

			// Use existing remote ID mapping if available, otherwise generate a UUID
			// to avoid cross-device ID collisions (local auto-increment IDs are not globally unique)
			std::string remoteClipId = GetRemoteIdByLocalId(clipId);
			if (remoteClipId.empty())
			{
				remoteClipId = CStringToStdString(NewGuidString());
			}
			clipJson["id"] = remoteClipId;
			SaveRemoteIdMapping(clipId, remoteClipId);
			clipJson["description"] = CStringToStdString(desc);
			clipJson["crc"] = static_cast<int64_t>(crc);
			clipJson["group_id"] = "";
			int localParentId = q.getIntField(_T("lParentID"));
			if (localParentId > 0)
			{
				std::string remoteGroupId = GetRemoteGroupIdByLocalId(localParentId);
				if (!remoteGroupId.empty())
					clipJson["group_id"] = remoteGroupId;
			}
			clipJson["short_cut"] = q.getIntField(_T("lShortCut"));
			clipJson["clip_order"] = q.getFloatField(_T("clipOrder"));
			clipJson["clip_group_order"] = q.getFloatField(_T("clipGroupOrder"));

			time_t updatedAt = (modDate > 0) ? modDate : lDate;
			if (updatedAt > 0)
			{
				struct tm gmtm;
				gmtime_s(&gmtm, &updatedAt);
				char timeBuf[32];
				strftime(timeBuf, sizeof(timeBuf), "%Y-%m-%dT%H:%M:%SZ", &gmtm);
				clipJson["updated_at"] = std::string(timeBuf);
			}

			json formatsArray;
			if (LoadClipFormats(clipId, formatsArray))
			{
				PendingClip pendingClip;
				pendingClip.clipId = clipId;
				pendingClip.clipJson = std::move(clipJson);
				pendingClip.formatsArray = std::move(formatsArray);
				pending.push_back(std::move(pendingClip));
			}
			else
			{
				clipJson["formats"] = json::array();
				clipsArray.push_back(clipJson);
				pageCount++;
			}

			q.nextRow();
		}
		lockDb.Unlock();

		// Phase 2 (no DB lock held): filter, pack, base64-encode and encrypt.
		// AES-GCM over a full page can take a while; doing it outside the
		// global DB lock keeps clipboard writes responsive.
		for (auto& pendingClip : pending)
		{
			json& clipJson = pendingClip.clipJson;
			FilterHDROPForSync(pendingClip.formatsArray);

			json serverFormats;
			for (const auto& fmt : pendingClip.formatsArray)
			{
				json serverFmt;
				serverFmt["format_type"] = fmt.value("format_type", 0);
				serverFmt["data"] = fmt.value("data", "");
				// Preserve metadata through the server: format_name restores
				// registered formats (e.g. "HTML Format") on other machines,
				// encoding tells the pull side exactly how many decode layers
				// to apply ("text" = plain UTF-8 payload, "base64" = payload
				// is itself a base64 of raw bytes).
				serverFmt["format_name"] = fmt.value("format_name", std::string());
				serverFmt["encoding"] = fmt.value("encoding", std::string());
				serverFormats.push_back(serverFmt);
			}
			clipJson["formats"] = serverFormats;

			// P0 FIX: Base64-encode all format data for wire transfer (server expects all data as base64)
			// This ensures text, binary, and HDROP formats are uniformly encoded before encryption
			for (auto& fmt : clipJson["formats"])
			{
				if (fmt.contains("data") && fmt["data"].is_string())
				{
					std::string raw = fmt["data"].get<std::string>();
					if (!raw.empty())
					{
						const BYTE* bytes = reinterpret_cast<const BYTE*>(raw.data());
						CStringA b64 = CCloudCrypto::Base64Encode(
							std::vector<BYTE>(bytes, bytes + raw.size()));
						fmt["data"] = std::string(b64.GetString());
					}
				}
			}

			EnterCriticalSection(&m_csSync);
			BOOL bCryptoInit = m_cryptoInitialized;
			LeaveCriticalSection(&m_csSync);
			if (bCryptoInit && !serverFormats.empty())
			{
				if (!EncryptClipFormats(clipJson["formats"]))
				{
					CString msg;
					msg.Format(_T("GetLocalClipsSince: encryption failed for clip %d, skipping"), pendingClip.clipId);
					LogCloudSync(msg);
					continue;
				}
			}

			clipsArray.push_back(clipJson);
			pageCount++;
		}

		hasMore = (pageCount >= limit);

		CString msg;
		msg.Format(_T("GetLocalClipsSince: page offset=%d, got %d clips"), offset, pageCount);
		LogCloudSync(msg);

		return TRUE;
	}
	catch (const CppSQLite3Exception& e)
	{
		CString err;
		err.Format(_T("GetLocalClipsSince SQLite error: %hs"), e.errorMessage());
		LogCloudSync(err);
		return FALSE;
	}
	catch (const std::exception& e)
	{
		CString err;
		err.Format(_T("GetLocalClipsSince error: %hs"), e.what());
		LogCloudSync(err);
		return FALSE;
	}
	catch (...)
	{
		LogCloudSync(_T("GetLocalClipsSince: unknown error"));
		return FALSE;
	}
}

// ---------------------------------------------------------------------------
// LoadClipFormats: Load all format data for a clip from the Data table
// ---------------------------------------------------------------------------
BOOL CCloudSyncManager::LoadClipFormats(int clipId, nlohmann::json& formatsArray)
{
	formatsArray = nlohmann::json::array();

	try
	{
		CString csSQL;
		csSQL.Format(_T("SELECT lID, strClipBoardFormat, ooData FROM Data ")
		             _T("WHERE lParentID = %d ORDER BY lID"), clipId);

		CSingleLock lockDb(&theApp.m_csDb, TRUE);
		CppSQLite3Query q = theApp.m_db.execQuery(csSQL);

		while (q.eof() == false)
		{
			int formatId = q.getIntField(_T("lID"));
			CString formatName = q.getStringField(_T("strClipBoardFormat"));

			// Get format type ID
			UINT cfType = GetFormatID(formatName);

			// Get blob data
			int nDataLen = 0;
			const unsigned char* cData = q.getBlobField(_T("ooData"), nDataLen);

			json formatJson;
			formatJson["format_id"] = formatId;
			formatJson["format_name"] = CStringToStdString(formatName);
			formatJson["format_type"] = (int)cfType;

			if (cData != nullptr && nDataLen > 0)
			{
				// For text formats, store as plain text
				if (cfType == CF_TEXT || cfType == CF_UNICODETEXT)
				{
					if (cfType == CF_UNICODETEXT)
					{
						// Convert UTF-16 to UTF-8
						CStringW wideData((LPCWSTR)cData, nDataLen / 2);
						CT2A utf8Data(wideData, CP_UTF8);
						formatJson["data"] = std::string(utf8Data.m_psz);
					}
					else
					{
						// CF_TEXT is ANSI (current ACP). JSON payload must be valid UTF-8
						// to avoid nlohmann::json::dump() throwing on invalid bytes,
						// which would permanently stall the push queue.
						int nChars = MultiByteToWideChar(CP_ACP, 0,
							reinterpret_cast<const char*>(cData), nDataLen, nullptr, 0);
						if (nChars <= 0)
						{
							formatJson["data"] = "";
						}
						else
						{
							std::wstring wideData(nChars, L'\0');
							MultiByteToWideChar(CP_ACP, 0,
								reinterpret_cast<const char*>(cData), nDataLen, &wideData[0], nChars);
							CT2A utf8Data(wideData.c_str(), CP_UTF8);
							formatJson["data"] = std::string(utf8Data.m_psz);
						}
					}
					formatJson["encoding"] = "text";
				}
				else
				{
					// For binary formats (images, files, etc.), use base64 encoding
					// This ensures Web frontend can correctly decode and display images (CF_DIB)
					std::vector<BYTE> binaryData(cData, cData + nDataLen);
					CStringA base64Data = CCloudCrypto::Base64Encode(binaryData);
					formatJson["data"] = std::string(base64Data.GetString());
					formatJson["encoding"] = "base64";
				}

				formatJson["data_size"] = nDataLen;
			}
			else
			{
				formatJson["data"] = "";
				formatJson["data_size"] = 0;
			}

			formatsArray.push_back(formatJson);
			q.nextRow();
		}

		return formatsArray.size() > 0;
	}
	catch (const CppSQLite3Exception& e)
	{
		CString err;
		err.Format(_T("LoadClipFormats SQLite error: %hs"), e.errorMessage());
		LogCloudSync(err);
		return FALSE;
	}
	catch (const std::exception& e)
	{
		CString err;
		err.Format(_T("LoadClipFormats error: %hs"), e.what());
		LogCloudSync(err);
		return FALSE;
	}
	catch (...)
	{
		LogCloudSync(_T("LoadClipFormats: unknown error"));
		return FALSE;
	}
}

// ---------------------------------------------------------------------------
// MergeRemoteClipToLocal: Merge a remote clip into local database with LWW
// Server sends: { id, description, crc, created_at, updated_at, group_id,
//                 short_cut, paste_count, formats: [{format_type, data, data_size}] }
// LWW: If local clip has newer updated_at, skip. If remote is newer, update.
// Returns the new/updated clip ID, or -1 on error
// ---------------------------------------------------------------------------
int CCloudSyncManager::MergeRemoteClipToLocal(const nlohmann::json& remoteClip, BOOL bForce)
{
	try
	{
		// Extract clip metadata from server's ClipDetail schema
		std::string serverIdStr = remoteClip.value("id", "");
		std::string desc = remoteClip.value("description", "");
		int64_t crc64 = remoteClip.value("crc", (int64_t)0);
		DWORD crc = static_cast<DWORD>(crc64);
		int shortcut = remoteClip.value("short_cut", 0);

		// Parse remote updated_at timestamp for LWW comparison
		time_t remoteUpdatedAt = 0;
		if (remoteClip.contains("updated_at"))
		{
			std::string updatedAtStr = remoteClip["updated_at"].get<std::string>();
			SYSTEMTIME st = {};
			if (sscanf_s(updatedAtStr.c_str(), "%04hd-%02hd-%02hdT%02hd:%02hd:%02hdZ",
				&st.wYear, &st.wMonth, &st.wDay,
				&st.wHour, &st.wMinute, &st.wSecond) == 6)
			{
				FILETIME ft;
				if (SystemTimeToFileTime(&st, &ft))
				{
					ULARGE_INTEGER uli;
					uli.LowPart = ft.dwLowDateTime;
					uli.HighPart = ft.dwHighDateTime;
					remoteUpdatedAt = static_cast<time_t>((uli.QuadPart - FILETIME_EPOCH_OFFSET) / 10000000ULL);
				}
			}
		}

		// FIRST: Check if we already have a mapping for this remote clip
		int existingId = -1;
		time_t localModDate = 0;
		if (!serverIdStr.empty())
		{
			existingId = GetLocalIdByRemoteId(serverIdStr);
			if (existingId > 0)
			{
				// Found existing mapping - load its modification time
				CSingleLock lockDb(&theApp.m_csDb, TRUE);
				CppSQLite3Statement stmt = theApp.m_db.compileStatement(
					_T("SELECT lModifiedDate FROM Main WHERE lID = ? AND bIsGroup = 0 LIMIT 1"));
				stmt.bind(1, existingId);
				CppSQLite3Query q = stmt.execQuery();
				if (q.eof() == false)
				{
					localModDate = (time_t)q.getInt64Field(_T("lModifiedDate"));
				}
				lockDb.Unlock();

				if (bForce)
				{
					// Force: delete and recreate
					DeleteLocalClip(existingId);
					existingId = -1;
				}
				else if (remoteUpdatedAt > localModDate)
				{
					// Remote is newer: update this clip's content
					DeleteLocalClip(existingId);
					existingId = -1;  // Will recreate below
				}
				else
				{
					// Local is newer: skip, keep mapping
					CString msg;
					msg.Format(_T("MergeRemoteClipToLocal: clip %hs exists locally (LWW: local wins)"), serverIdStr.c_str());
					LogCloudSync(msg);
					return existingId;
				}
			}
		}

		// If no mapping found, fall through to existing CRC/description match logic
		if (existingId <= 0)
		{
			// Check if clip already exists locally (by CRC match - same content)
		try
		{
			// Primary check: CRC match (same content already exists)
			// Use parameterized query to prevent SQL injection
			CSingleLock lockDb(&theApp.m_csDb, TRUE);
			CString csSQL;
			csSQL.Format(_T("SELECT lID, lModifiedDate, mText FROM Main WHERE CRC = ? AND bIsGroup = 0 LIMIT 1"));
			
			CppSQLite3Statement stmt = theApp.m_db.compileStatement(csSQL);
			stmt.bind(1, (int)crc);
			CppSQLite3Query q = stmt.execQuery();
			
			if (q.eof() == false)
			{
				existingId = q.getIntField(_T("lID"));
				localModDate = (time_t)q.getInt64Field(_T("lModifiedDate"));
				CString localText = q.getStringField(_T("mText"), _T(""));
				CString remoteDesc(CA2W(desc.c_str(), CP_UTF8));
				// Compare full content to detect CRC-32 collisions
				if (localText != remoteDesc)
				{
					LogCloudSync(_T("MergeRemoteClipToLocal: CRC collision detected (mText differs), treating as new clip"));
					existingId = -1;
				}
			}
			lockDb.Unlock();
		}
		catch (...)
		{
			LogCloudSync(_T("MergeRemoteClipToLocal: CRC query failed, will create new clip"));
		}
		}

		if (existingId > 0)
		{
			// Clip with same content (CRC) already exists locally
			if (bForce)
			{
				// Force mode: unconditionally replace local with remote
				int deletedId = existingId;
				DeleteLocalClip(existingId);
				existingId = -1;
				CString msg;
				msg.Format(_T("MergeRemoteClipToLocal: force override, deleting clip %d to replace with remote"), deletedId);
				LogCloudSync(msg);
				// Do NOT return - fall through to create new clip with remote content
			}
			else if (remoteUpdatedAt > localModDate)
			{
				// Remote clip is newer - update local clip's modification time
				// (Content is same per CRC match, so no need to update formats)
				CSingleLock lockDb(&theApp.m_csDb, TRUE);
				CString csUpdateSQL;
				csUpdateSQL.Format(_T("UPDATE Main SET lModifiedDate = %lld WHERE lID = %d"),
				                   (__int64)remoteUpdatedAt, existingId);
				theApp.m_db.execDML(csUpdateSQL);

				CString msg;
				msg.Format(_T("MergeRemoteClipToLocal: clip %d exists, remote newer (CRC match), updated timestamp"), existingId);
				LogCloudSync(msg);
				SaveRemoteIdMapping(existingId, serverIdStr);
				return existingId;
			}
			else
			{
				// Local clip is same age or newer - skip (LWW: local wins)
				CString msg;
				msg.Format(_T("MergeRemoteClipToLocal: duplicate clip (CRC=%d, local=%lld, remote=%lld), skipping (LWW: local wins)"),
				           crc, (long long)localModDate, (long long)remoteUpdatedAt);
				LogCloudSync(msg);
				SaveRemoteIdMapping(existingId, serverIdStr);
				return existingId;
			}
		}

		// No CRC match - check if description matches (fallback for clips without CRC)
		if (!desc.empty())
		{
			try
			{
				// Use parameterized query to prevent SQL injection
				CSingleLock lockDb(&theApp.m_csDb, TRUE);
				CString csSQL;
				csSQL.Format(_T("SELECT lID, lModifiedDate, CRC FROM Main WHERE mText = ? AND bIsGroup = 0 LIMIT 1"));
				
				CppSQLite3Statement stmt = theApp.m_db.compileStatement(csSQL);
				stmt.bind(1, CString(CA2W(desc.c_str(), CP_UTF8)));
				CppSQLite3Query q = stmt.execQuery();
				
				if (q.eof() == false)
				{
					int descMatchId = q.getIntField(_T("lID"));
					localModDate = (time_t)q.getInt64Field(_T("lModifiedDate"));
					DWORD localCRC = (DWORD)q.getIntField(_T("CRC"));

					if (bForce)
					{
						// Force mode: unconditionally replace this clip
						existingId = descMatchId;
					}
					// Same description but different CRC -> different content
					// LWW: only skip if local is same age or newer
					else if (remoteUpdatedAt <= localModDate)
					{
						time_t timeDiff = localModDate - remoteUpdatedAt;
						if (timeDiff <= 1 && localCRC != crc)
						{
							// Conflict: both changed within 1s with different content
							// Save remote as a new clip (don't replace local)
							CString msg;
							msg.Format(_T("MergeRemoteClipToLocal: CONFLICT (same desc, different CRC, local=%lld, remote=%lld, diff=%llds), saving remote as new clip"),
							           (long long)localModDate, (long long)remoteUpdatedAt, (long long)timeDiff);
							LogCloudSync(msg);
						}
						else
						{
							CString msg;
							msg.Format(_T("MergeRemoteClipToLocal: same description, different CRC, local is newer (local=%lld, remote=%lld), skipping"),
							           (long long)localModDate, (long long)remoteUpdatedAt);
							LogCloudSync(msg);
							SaveRemoteIdMapping(descMatchId, serverIdStr);
							return descMatchId;
						}
					}
					else
					{
						// Remote is newer - will replace this clip's content
						existingId = descMatchId;
					}
				}
			}
			catch (...)
			{
				LogCloudSync(_T("MergeRemoteClipToLocal: description match query failed, will create new clip"));
			}
		}

		// Delete existing clip if we found one that needs to be replaced.
		// Only delete-then-rebuild when remote has formats; otherwise update
		// metadata in place to preserve local format data.
		bool remoteHasFormats = remoteClip.contains("formats") &&
			remoteClip["formats"].is_array() && !remoteClip["formats"].empty();
		if (existingId > 0 && remoteHasFormats)
		{
			DeleteLocalClip(existingId);
			existingId = -1;  // Will create fresh clip below
		}
		else if (existingId > 0)
		{
			// Remote has no formats — keep local formats, update metadata only
			CSingleLock lockDb(&theApp.m_csDb, TRUE);
			CString csUpdateSQL;
			csUpdateSQL.Format(_T("UPDATE Main SET lModifiedDate = %lld, CRC = %d WHERE lID = %d"),
				(__int64)remoteUpdatedAt, crc, existingId);
			theApp.m_db.execDML(csUpdateSQL);
			SaveRemoteIdMapping(existingId, serverIdStr);
			return existingId;
		}

		// Create new clip in local database
		CClip newClip;
		newClip.m_Desc = CString(CA2W(desc.c_str(), CP_UTF8));
		newClip.m_CRC = crc;
		newClip.m_parentId = -1;  // Top-level clip
		// Handle group_id from remote
		if (remoteClip.contains("group_id") && !remoteClip["group_id"].is_null())
		{
			std::string remoteGroupId = remoteClip["group_id"].get<std::string>();
			if (!remoteGroupId.empty())
			{
				int localGroupId = GetLocalGroupIdByRemoteId(remoteGroupId);
				if (localGroupId > 0)
					newClip.m_parentId = localGroupId;
			}
		}
		newClip.m_bIsGroup = FALSE;

		// Use remote's updated_at as the clip timestamp (preserves ordering)
		if (remoteUpdatedAt > 0)
		{
			newClip.m_Time = CTime((time_t)remoteUpdatedAt);
		}
		else
		{
			newClip.m_Time = CTime::GetCurrentTime();
		}

		// Handle clip_order and clip_group_order from remote
		if (remoteClip.contains("clip_order"))
			newClip.m_clipOrder = remoteClip["clip_order"].get<double>();
		if (remoteClip.contains("clip_group_order"))
			newClip.m_clipGroupOrder = remoteClip["clip_group_order"].get<double>();

		// Load formats from server response
		if (remoteClip.contains("formats") && remoteClip["formats"].is_array())
		{
			for (const auto& formatJson : remoteClip["formats"])
			{
				std::string dataStr = formatJson.value("data", "");
				int formatType = formatJson.value("format_type", 0);

				if (dataStr.empty())
					continue;

				// P0 FIX: Base64-decode wire format data (server always returns base64)
				// Layer 1 always strips the wire encoding. Layer 2 depends on the
				// "encoding" marker pushed by the sender:
				//   "text"   -> payload is plain UTF-8 text, no second layer
				//   "base64" -> payload is itself base64 of the raw bytes
				//   (absent) -> legacy row: text formats are single-layer, other
				//               formats were double-encoded by older builds
				std::string encoding = formatJson.value("encoding", std::string());
				{
					CStringA b64Data(dataStr.c_str());
					std::vector<BYTE> decoded = CCloudCrypto::Base64Decode(b64Data);
					if (!decoded.empty())
					{
						dataStr = std::string(decoded.begin(), decoded.end());
					}

					bool bSecondLayer =
						(encoding == "base64") ||
						(encoding.empty() && formatType != CF_TEXT &&
						 formatType != CF_UNICODETEXT && formatType != CF_HDROP);
					if (bSecondLayer)
					{
						CStringA b64Again(dataStr.c_str());
						std::vector<BYTE> decodedAgain = CCloudCrypto::Base64Decode(b64Again);
						if (!decodedAgain.empty())
						{
							dataStr = std::string(decodedAgain.begin(), decodedAgain.end());
						}
					}
				}

				HGLOBAL hGlobal = nullptr;

				// Special handling for CF_HDROP: push side replaces file data with
				// JSON path metadata {"type":"file_paths","paths":[...],"count":N}.
				// Rebuild a valid DROPFILES structure so pasting file references works.
				if (formatType == CF_HDROP && !dataStr.empty())
				{
					try
					{
						auto pathMeta = nlohmann::json::parse(dataStr);
						if (pathMeta.is_object() && pathMeta.value("type", "") == "file_paths" && pathMeta.contains("paths"))
						{
							auto paths = pathMeta["paths"];
							// Build DROPFILES header + wide-char file paths (double NUL terminated)
							DROPFILES df = { sizeof(DROPFILES), {0,0}, FALSE, TRUE };
							std::wstring wideBuf;
							for (const auto& p : paths)
							{
								std::string utf8 = p.get<std::string>();
								CA2W w(utf8.c_str(), CP_UTF8);
								wideBuf += w.m_psz;
								wideBuf += L'\0';
							}
							wideBuf += L'\0'; // double NUL terminator
							SIZE_T totalSize = sizeof(DROPFILES) + (wideBuf.length() * sizeof(wchar_t));
							hGlobal = GlobalAlloc(GMEM_MOVEABLE | GMEM_SHARE, totalSize);
							if (hGlobal)
							{
								BYTE* pData = (BYTE*)GlobalLock(hGlobal);
								if (pData)
								{
									memcpy(pData, &df, sizeof(DROPFILES));
									memcpy(pData + sizeof(DROPFILES), wideBuf.data(), wideBuf.length() * sizeof(wchar_t));
								}
								GlobalUnlock(hGlobal);
								if (!pData)
								{
									GlobalFree(hGlobal);
									hGlobal = nullptr;
								}
							}
						}
					}
					catch (...) { /* not JSON pathMeta — fall through to normal binary path */ }
				}

				if (hGlobal == nullptr)
				{
				if (formatType == CF_UNICODETEXT)
				{
					CStringA utf8Data(dataStr.c_str());
					int wideLen = MultiByteToWideChar(CP_UTF8, 0,
						utf8Data.GetString(), utf8Data.GetLength(), nullptr, 0);
					if (wideLen > 0)
					{
						hGlobal = GlobalAlloc(GMEM_MOVEABLE, (wideLen + 1) * sizeof(wchar_t));
						if (hGlobal)
						{
							wchar_t* pData = (wchar_t*)GlobalLock(hGlobal);
							if (pData)
							{
								MultiByteToWideChar(CP_UTF8, 0,
									utf8Data.GetString(), utf8Data.GetLength(),
									pData, wideLen);
								pData[wideLen] = L'\0';
							}
							GlobalUnlock(hGlobal);
							if (!pData)
							{
								GlobalFree(hGlobal);
								hGlobal = nullptr;
							}
						}
					}
				}
				else if (formatType == CF_TEXT)
				{
					// Push side converted ACP→UTF-8, so we need the reverse UTF-8→ACP
					CStringW wideText = CA2W(dataStr.c_str(), CP_UTF8);
					CT2A ansiText(wideText, CP_ACP);
					hGlobal = GlobalAlloc(GMEM_MOVEABLE, ansiText.m_psz ? strlen(ansiText.m_psz) + 1 : 1);
					if (hGlobal)
					{
						char* pData = (char*)GlobalLock(hGlobal);
						if (pData)
						{
							if (ansiText.m_psz)
							{
								strcpy_s(pData, GlobalSize(hGlobal), ansiText.m_psz);
							}
							else
							{
								pData[0] = '\0';
							}
						}
						GlobalUnlock(hGlobal);
						if (!pData)
						{
							GlobalFree(hGlobal);
							hGlobal = nullptr;
						}
					}
				}
				else
				{
					// Raw bytes: binary formats (CF_DIB images etc.), HDROP JSON
					// metadata and registered text formats (HTML Format, RTF) are
					// stored verbatim — no charset round-trip, matching the bytes
					// the push side read from its database.
					size_t rawSize = dataStr.size();
					hGlobal = GlobalAlloc(GMEM_MOVEABLE, rawSize + 1);
					if (hGlobal)
					{
						BYTE* pData = (BYTE*)GlobalLock(hGlobal);
						if (pData)
						{
							if (rawSize > 0)
								memcpy(pData, dataStr.data(), rawSize);
							pData[rawSize] = 0;
						}
						GlobalUnlock(hGlobal);
						if (!pData)
						{
							GlobalFree(hGlobal);
							hGlobal = nullptr;
						}
					}
				}
				}

				if (hGlobal)
				{
					// Map server format_type to Windows clipboard format.
					// Registered format IDs are session/machine specific, so the
					// pushed format_name (when present) is authoritative; the
					// numeric switch only covers legacy rows and web pushes.
					UINT cfType = 0;
					std::string formatName = formatJson.value("format_name", std::string());
					if (!formatName.empty())
					{
						cfType = GetFormatID(CA2W(formatName.c_str(), CP_UTF8));
					}
					if (cfType == 0)
					{
						switch (formatType)
						{
							case 1:  cfType = CF_TEXT; break;
							case 13: cfType = CF_UNICODETEXT; break;
							case 8:  cfType = CF_DIB; break;
							case 49: cfType = RegisterClipboardFormat(_T("HTML Format")); break;
							case 15: cfType = CF_HDROP; break;
							default: cfType = formatType; break;
						}
					}

					CClipFormat cf;
					cf.m_cfType = cfType;
					cf.m_hgData = hGlobal;
					cf.m_dataId = -1;
					cf.m_parentId = -1;
					newClip.m_Formats.Add(cf);
				}
			}
		}

		// Save to database
		if (newClip.m_Formats.GetSize() > 0 || !newClip.m_Desc.IsEmpty())
		{
			if (newClip.AddToDB(false, true))
			{
				SaveRemoteIdMapping(newClip.m_id, serverIdStr);
				if (CGetSetOptions::GetLogClipboardContent())
				{
					CString msg;
					msg.Format(_T("MergeRemoteClipToLocal: clip added (ID=%d, CRC=%d, desc='%s')"),
					           newClip.m_id, crc, newClip.m_Desc.Left(50).GetString());
					LogCloudSync(msg);
				}
				return newClip.m_id;
			}
			else
			{
				LogCloudSync(_T("MergeRemoteClipToLocal: AddToDB failed"));
			}
		}

		return -1;
	}
	catch (const CppSQLite3Exception& e)
	{
		CString err;
		err.Format(_T("MergeRemoteClipToLocal SQLite error: %hs"), e.errorMessage());
		LogCloudSync(err);
		return -1;
	}
	catch (const std::exception& e)
	{
		CString err;
		err.Format(_T("MergeRemoteClipToLocal error: %hs"), e.what());
		LogCloudSync(err);
		return -1;
	}
	catch (...)
	{
		LogCloudSync(_T("MergeRemoteClipToLocal: unknown error"));
		return -1;
	}
}

// ---------------------------------------------------------------------------
// DeleteLocalClip: Delete a clip from local database (for sync deletions)
// Returns TRUE if clip was found and deleted, FALSE otherwise
// ---------------------------------------------------------------------------
BOOL CCloudSyncManager::DeleteLocalClip(int clipId)
{
	try
	{
		// Check if clip exists
		CSingleLock lockDb(&theApp.m_csDb, TRUE);
		CString csCheckSQL;
		csCheckSQL.Format(_T("SELECT lID FROM Main WHERE lID = %d"), clipId);
		
		CppSQLite3Query checkQ = theApp.m_db.execQuery(csCheckSQL);
		if (checkQ.eof())
		{
			// Clip doesn't exist locally, nothing to delete
			return FALSE;
		}

		// Delete clip (this will also trigger the delete_data_trigger to clean up Data table)
		CString csDeleteSQL;
		csDeleteSQL.Format(_T("DELETE FROM Main WHERE lID = %d"), clipId);
		
		theApp.m_db.execDML(csDeleteSQL);

		// Clean up the mapping table to avoid stale entries that could collide
		// with future clips reusing the same local_id slot.
		{
			CppSQLite3Statement stmt = theApp.m_db.compileStatement(
				_T("DELETE FROM CloudClipMap WHERE local_id = ?"));
			stmt.bind(1, clipId);
			stmt.execDML();
		}
		CString msg;
		msg.Format(_T("DeleteLocalClip: clip %d deleted from local DB"), clipId);
		LogCloudSync(msg);

		return TRUE;
	}
	catch (const CppSQLite3Exception& e)
	{
		CString err;
		err.Format(_T("DeleteLocalClip SQLite error: %hs"), e.errorMessage());
		LogCloudSync(err);
		return FALSE;
	}
	catch (const std::exception& e)
	{
		CString err;
		err.Format(_T("DeleteLocalClip error: %hs"), e.what());
		LogCloudSync(err);
		return FALSE;
	}
	catch (...)
	{
		LogCloudSync(_T("DeleteLocalClip: unknown error"));
		return FALSE;
	}
}

// ---------------------------------------------------------------------------
// EnsureMappingTable: Create CloudClipMap table if it doesn't exist (M1)
// Maps server-side string clip IDs to local integer clip IDs
// ---------------------------------------------------------------------------
void CCloudSyncManager::EnsureMappingTable()
{
	try
	{
		CSingleLock lockDb(&theApp.m_csDb, TRUE);
		CString csSQL;
		csSQL.Format(_T("CREATE TABLE IF NOT EXISTS CloudClipMap (")
		             _T("local_id INTEGER PRIMARY KEY,")
		             _T("remote_id TEXT NOT NULL UNIQUE,")
		             _T("created_at INTEGER DEFAULT (strftime('%%s','now'))")
		             _T(")"));
		theApp.m_db.execDML(csSQL);
		LogCloudSync(_T("EnsureMappingTable: CloudClipMap table ready."));
	}
	catch (const CppSQLite3Exception& e)
	{
		CString err;
		err.Format(_T("EnsureMappingTable SQLite error: %hs"), e.errorMessage());
		LogCloudSync(err);
	}
	catch (...)
	{
		LogCloudSync(_T("EnsureMappingTable: unknown error"));
	}
}

// ---------------------------------------------------------------------------
// SaveRemoteIdMapping: Insert or update a local-to-remote ID mapping (M1)
// ---------------------------------------------------------------------------
void CCloudSyncManager::SaveRemoteIdMapping(int localId, const std::string& remoteId)
{
	if (localId <= 0 || remoteId.empty())
		return;

	try
	{
		CSingleLock lockDb(&theApp.m_csDb, TRUE);
		CString csSQL = _T("INSERT OR REPLACE INTO CloudClipMap (local_id, remote_id) VALUES (?, ?)");
		CppSQLite3Statement stmt = theApp.m_db.compileStatement(csSQL);
		stmt.bind(1, localId);
		stmt.bind(2, CString(remoteId.c_str()));
		stmt.execDML();
	}
	catch (const CppSQLite3Exception& e)
	{
		CString err;
		err.Format(_T("SaveRemoteIdMapping SQLite error: %hs"), e.errorMessage());
		LogCloudSync(err);
	}
	catch (...)
	{
		LogCloudSync(_T("SaveRemoteIdMapping: unknown error"));
	}
}

// ---------------------------------------------------------------------------
// GetLocalIdByRemoteId: Look up local clip ID by server string ID (M1)
// Returns -1 if not found
// ---------------------------------------------------------------------------
int CCloudSyncManager::GetLocalIdByRemoteId(const std::string& remoteId)
{
	if (remoteId.empty())
		return -1;

	try
	{
		CSingleLock lockDb(&theApp.m_csDb, TRUE);
		CString csSQL = _T("SELECT local_id FROM CloudClipMap WHERE remote_id = ? LIMIT 1");
		CppSQLite3Statement stmt = theApp.m_db.compileStatement(csSQL);
		stmt.bind(1, CString(remoteId.c_str()));
		CppSQLite3Query q = stmt.execQuery();
		if (q.eof() == false)
		{
			return q.getIntField(_T("local_id"));
		}
	}
	catch (const CppSQLite3Exception& e)
	{
		CString err;
		err.Format(_T("GetLocalIdByRemoteId SQLite error: %hs"), e.errorMessage());
		LogCloudSync(err);
	}
	catch (...)
	{
		LogCloudSync(_T("GetLocalIdByRemoteId: unknown error"));
	}
	return -1;
}

// ---------------------------------------------------------------------------
// GetRemoteIdByLocalId: Look up remote clip ID by local integer ID (M1)
// Returns empty string if not found
// ---------------------------------------------------------------------------
std::string CCloudSyncManager::GetRemoteIdByLocalId(int localId)
{
	if (localId <= 0)
		return std::string();

	try
	{
		CSingleLock lockDb(&theApp.m_csDb, TRUE);
		CString csSQL;
		csSQL.Format(_T("SELECT remote_id FROM CloudClipMap WHERE local_id = %d LIMIT 1"), localId);
		CppSQLite3Query q = theApp.m_db.execQuery(csSQL);
		if (q.eof() == false)
		{
			CString remoteId = q.getStringField(_T("remote_id"));
			return CStringToStdString(remoteId);
		}
	}
	catch (const CppSQLite3Exception& e)
	{
		CString err;
		err.Format(_T("GetRemoteIdByLocalId SQLite error: %hs"), e.errorMessage());
		LogCloudSync(err);
	}
	catch (...)
	{
		LogCloudSync(_T("GetRemoteIdByLocalId: unknown error"));
	}
	return std::string();
}

// ---------------------------------------------------------------------------
// EnsureGroupMappingTable: Create CloudGroupMap table if it doesn't exist
// ---------------------------------------------------------------------------
void CCloudSyncManager::EnsureGroupMappingTable()
{
	try
	{
		CSingleLock lockDb(&theApp.m_csDb, TRUE);
		CString csSQL;
		csSQL.Format(_T("CREATE TABLE IF NOT EXISTS CloudGroupMap (")
		             _T("local_id INTEGER PRIMARY KEY,")
		             _T("remote_id TEXT NOT NULL UNIQUE")
		             _T(")"));
		theApp.m_db.execDML(csSQL);
		LogCloudSync(_T("EnsureGroupMappingTable: CloudGroupMap table ready."));
	}
	catch (const CppSQLite3Exception& e)
	{
		CString err;
		err.Format(_T("EnsureGroupMappingTable SQLite error: %hs"), e.errorMessage());
		LogCloudSync(err);
	}
	catch (...)
	{
		LogCloudSync(_T("EnsureGroupMappingTable: unknown error"));
	}
}

// ---------------------------------------------------------------------------
// SaveRemoteGroupIdMapping: Insert or update a local-to-remote group ID mapping
// ---------------------------------------------------------------------------
void CCloudSyncManager::SaveRemoteGroupIdMapping(int localId, const std::string& remoteId)
{
	if (localId <= 0 || remoteId.empty())
		return;

	try
	{
		CSingleLock lockDb(&theApp.m_csDb, TRUE);
		CString csSQL = _T("INSERT OR REPLACE INTO CloudGroupMap (local_id, remote_id) VALUES (?, ?)");
		CppSQLite3Statement stmt = theApp.m_db.compileStatement(csSQL);
		stmt.bind(1, localId);
		stmt.bind(2, CString(remoteId.c_str()));
		stmt.execDML();
	}
	catch (const CppSQLite3Exception& e)
	{
		CString err;
		err.Format(_T("SaveRemoteGroupIdMapping SQLite error: %hs"), e.errorMessage());
		LogCloudSync(err);
	}
	catch (...)
	{
		LogCloudSync(_T("SaveRemoteGroupIdMapping: unknown error"));
	}
}

// ---------------------------------------------------------------------------
// GetLocalGroupIdByRemoteId: Look up local group ID by remote string ID
// Returns -1 if not found
// ---------------------------------------------------------------------------
int CCloudSyncManager::GetLocalGroupIdByRemoteId(const std::string& remoteId)
{
	if (remoteId.empty())
		return -1;

	try
	{
		CSingleLock lockDb(&theApp.m_csDb, TRUE);
		CString csSQL = _T("SELECT local_id FROM CloudGroupMap WHERE remote_id = ? LIMIT 1");
		CppSQLite3Statement stmt = theApp.m_db.compileStatement(csSQL);
		stmt.bind(1, CString(remoteId.c_str()));
		CppSQLite3Query q = stmt.execQuery();
		if (q.eof() == false)
		{
			return q.getIntField(_T("local_id"));
		}
	}
	catch (const CppSQLite3Exception& e)
	{
		CString err;
		err.Format(_T("GetLocalGroupIdByRemoteId SQLite error: %hs"), e.errorMessage());
		LogCloudSync(err);
	}
	catch (...)
	{
		LogCloudSync(_T("GetLocalGroupIdByRemoteId: unknown error"));
	}
	return -1;
}

// ---------------------------------------------------------------------------
// GetRemoteGroupIdByLocalId: Look up remote group ID by local integer ID
// Returns empty string if not found
// ---------------------------------------------------------------------------
std::string CCloudSyncManager::GetRemoteGroupIdByLocalId(int localId)
{
	if (localId <= 0)
		return std::string();

	try
	{
		CSingleLock lockDb(&theApp.m_csDb, TRUE);
		CString csSQL;
		csSQL.Format(_T("SELECT remote_id FROM CloudGroupMap WHERE local_id = %d LIMIT 1"), localId);
		CppSQLite3Query q = theApp.m_db.execQuery(csSQL);
		if (q.eof() == false)
		{
			CString remoteId = q.getStringField(_T("remote_id"));
			return CStringToStdString(remoteId);
		}
	}
	catch (const CppSQLite3Exception& e)
	{
		CString err;
		err.Format(_T("GetRemoteGroupIdByLocalId SQLite error: %hs"), e.errorMessage());
		LogCloudSync(err);
	}
	catch (...)
	{
		LogCloudSync(_T("GetRemoteGroupIdByLocalId: unknown error"));
	}
	return std::string();
}

// ---------------------------------------------------------------------------
// DeleteRemoteGroupIdMapping: Delete group mapping by local ID
// ---------------------------------------------------------------------------
void CCloudSyncManager::DeleteRemoteGroupIdMapping(int localId)
{
	if (localId <= 0)
		return;

	try
	{
		CSingleLock lockDb(&theApp.m_csDb, TRUE);
		CString csSQL;
		csSQL.Format(_T("DELETE FROM CloudGroupMap WHERE local_id = %d"), localId);
		theApp.m_db.execDML(csSQL);
	}
	catch (const CppSQLite3Exception& e)
	{
		CString err;
		err.Format(_T("DeleteRemoteGroupIdMapping SQLite error: %hs"), e.errorMessage());
		LogCloudSync(err);
	}
	catch (...)
	{
		LogCloudSync(_T("DeleteRemoteGroupIdMapping: unknown error"));
	}
}

// ---------------------------------------------------------------------------
// DeleteRemoteGroupIdMappingByRemote: Delete group mapping by remote ID
// ---------------------------------------------------------------------------
void CCloudSyncManager::DeleteRemoteGroupIdMappingByRemote(const std::string& remoteId)
{
	if (remoteId.empty())
		return;

	try
	{
		CSingleLock lockDb(&theApp.m_csDb, TRUE);
		CString csSQL = _T("DELETE FROM CloudGroupMap WHERE remote_id = ?");
		CppSQLite3Statement stmt = theApp.m_db.compileStatement(csSQL);
		stmt.bind(1, CString(remoteId.c_str()));
		stmt.execDML();
	}
	catch (const CppSQLite3Exception& e)
	{
		CString err;
		err.Format(_T("DeleteRemoteGroupIdMappingByRemote SQLite error: %hs"), e.errorMessage());
		LogCloudSync(err);
	}
	catch (...)
	{
		LogCloudSync(_T("DeleteRemoteGroupIdMappingByRemote: unknown error"));
	}
}

// ---------------------------------------------------------------------------
// PushGroups: Push local groups to cloud (creates/updates groups on server)
// ---------------------------------------------------------------------------
std::vector<std::string> CCloudSyncManager::PushGroups()
{
	std::vector<std::string> newGroupIds;
	EnsureHttpClient();
	// Serialize with any concurrent sync/quick-sync push to avoid duplicate
	// group creation from parallel threads (m_csGroupsPush)
	EnterCriticalSection(&m_csGroupsPush);
	try
	{
		// Collect all groups first (under DB lock), then release lock before HTTP calls
		struct GroupInfo {
			int localId = 0;
			CString name;
			CString desc;
			int localParentId = 0;
			std::string remoteId;
			std::string parentRemoteId;
		};
		std::vector<GroupInfo> groups;
		{
			CSingleLock lockDb(&theApp.m_csDb, TRUE);
			CppSQLite3Query q = theApp.m_db.execQuery(
				_T("SELECT lID, mText, m_Description, lParentID FROM Main WHERE bIsGroup = 1 AND (lDontSync IS NULL OR lDontSync = 0)"));

			while (!q.eof())
			{
				GroupInfo gi;
				gi.localId = q.getIntField(_T("lID"));
				gi.name = q.getStringField(_T("mText"));
				gi.desc = q.getStringField(_T("m_Description"));
				gi.localParentId = q.getIntField(_T("lParentID"));
				gi.remoteId = GetRemoteGroupIdByLocalId(gi.localId);
				if (gi.localParentId > 0)
					gi.parentRemoteId = GetRemoteGroupIdByLocalId(gi.localParentId);
				groups.push_back(gi);
				q.nextRow();
			}
		}

		// Process each group (HTTP calls outside DB lock)
		for (const auto& gi : groups)
		{
			std::string groupName = CStringToStdString(gi.name);
			std::string groupDesc = CStringToStdString(gi.desc);

			nlohmann::json body;
			body["name"] = groupName;
			body["description"] = groupDesc;
			if (!gi.parentRemoteId.empty())
				body["parent_id"] = gi.parentRemoteId;

			if (gi.remoteId.empty())
			{
				// Create new group
				// Copy the client under the lock, then perform network I/O
				// without holding it (a slow request must not block other
				// sync operations).
				std::shared_ptr<httplib::Client> client;
				EnterCriticalSection(&m_csHttpClient);
				client = m_httpClient;
				LeaveCriticalSection(&m_csHttpClient);
				auto res = client ? client->Post("/api/v1/groups", body.dump(), "application/json") : httplib::Result();
				if (res && res->status == 200)
				{
					try
					{
						auto resp = nlohmann::json::parse(res->body);
						if (resp.contains("data") && resp["data"].contains("id"))
						{
							CSingleLock lockDb(&theApp.m_csDb, TRUE);
							SaveRemoteGroupIdMapping(gi.localId, resp["data"]["id"].get<std::string>());
							newGroupIds.push_back(resp["data"]["id"].get<std::string>());
						}
					}
					catch (...)
					{
						LogCloudSync(_T("PushGroups: failed to process group response"));
					}
				}
			}
			else
			{
				// Update existing group
				// Copy the client under the lock, then perform network I/O
				// without holding it (a slow request must not block other
				// sync operations).
				std::shared_ptr<httplib::Client> client;
				EnterCriticalSection(&m_csHttpClient);
				client = m_httpClient;
				LeaveCriticalSection(&m_csHttpClient);
				auto res = client ? client->Put(("/api/v1/groups/" + gi.remoteId).c_str(), body.dump(), "application/json") : httplib::Result();
				if (!res || res->status != 200)
				{
					CString err;
					err.Format(_T("PushGroups: failed to update group %hs (HTTP %d)"), gi.remoteId.c_str(), res ? res->status : 0);
					LogCloudSync(err);
				}
			}
		}
	}
	catch (const std::exception& e)
	{
		CString err;
		err.Format(_T("PushGroups error: %hs"), e.what());
		LogCloudSync(err);
	}
	catch (...)
	{
		// CppSQLite3Exception does not derive from std::exception; a guard is
		// required here so m_csGroupsPush is always released (no deadlock).
		LogCloudSync(_T("PushGroups error: unknown exception"));
	}
	LeaveCriticalSection(&m_csGroupsPush);
	return newGroupIds;
}

// ---------------------------------------------------------------------------
// PullGroups: Pull groups from cloud (creates/updates local groups from server)
// ---------------------------------------------------------------------------
void CCloudSyncManager::PullGroups()
{
	EnsureHttpClient();
	try
	{
		std::set<std::string> seenRemoteIds;

		int page = 1;
		bool hasMore = true;
		// 仅当全部分页成功拉取时才执行清理；中途失败（网络/鉴权/解析）不得据不完整快照删除本地
		bool bAllPagesOk = true;

		while (hasMore)
		{
			std::string url = "/api/v1/groups?page=" + std::to_string(page) + "&per_page=200";
			// Copy the client under the lock, then perform network I/O without
			// holding it (a slow request must not block other sync operations).
			std::shared_ptr<httplib::Client> client;
			EnterCriticalSection(&m_csHttpClient);
			client = m_httpClient;
			LeaveCriticalSection(&m_csHttpClient);
			auto res = client ? client->Get(url.c_str()) : httplib::Result();
			if (!res || res->status != 200)
			{
				bAllPagesOk = false;
				break;
			}

			try
			{
				auto resp = nlohmann::json::parse(res->body);
				if (!resp.contains("data") || !resp["data"].contains("items"))
				{
					bAllPagesOk = false;
					break;
				}

				auto& items = resp["data"]["items"];

				// Phase 1: Create/update all groups
				for (auto& item : items)
				{
					std::string remoteId = item["id"].value("", "");
					std::string name = item["name"].value("", "");
					std::string description = item["description"].value("", "");

					if (remoteId.empty()) continue;

					seenRemoteIds.insert(remoteId);

					int localId = GetLocalGroupIdByRemoteId(remoteId);

					CSingleLock lockDb(&theApp.m_csDb, TRUE);

					if (localId <= 0)
					{
						CString csName = CString(CA2W(name.c_str(), CP_UTF8));
						CString csDesc = CString(CA2W(description.c_str(), CP_UTF8));

						CppSQLite3Statement stmt = theApp.m_db.compileStatement(
							_T("INSERT INTO Main (lDate, mText, m_Description, lDontAutoDelete, bIsGroup, lParentID, stickyClipOrder, stickyClipGroupOrder, lDontSync) ")
							_T("VALUES (?, ?, ?, 0, 1, -1, -(2147483647), -(2147483647), 0)"));
						stmt.bind(1, (sqlite3_int64)CTime::GetCurrentTime().GetTime());
						stmt.bind(2, csName);
						stmt.bind(3, csDesc);
						stmt.execDML();

						localId = (int)theApp.m_db.lastRowId();

						if (localId > 0)
							SaveRemoteGroupIdMapping(localId, remoteId);
					}
					else
					{
						CString csName = CString(CA2W(name.c_str(), CP_UTF8));
						CString csDesc = CString(CA2W(description.c_str(), CP_UTF8));

						CppSQLite3Statement stmt = theApp.m_db.compileStatement(
							_T("UPDATE Main SET mText = ?, m_Description = ?, lModifiedDate = ? WHERE lID = ?"));
						stmt.bind(1, csName);
						stmt.bind(2, csDesc);
						stmt.bind(3, (sqlite3_int64)CTime::GetCurrentTime().GetTime());
						stmt.bind(4, localId);
						stmt.execDML();
					}
				}

				// Phase 2: Set parent relationships
				for (auto& item : items)
				{
					std::string remoteId = item["id"].value("", "");
					std::string parentRemoteId = item["parent_id"].value("", "");

					if (remoteId.empty()) continue;
					if (parentRemoteId.empty()) continue;

					int localId = GetLocalGroupIdByRemoteId(remoteId);
					int localParentId = GetLocalGroupIdByRemoteId(parentRemoteId);

					if (localId > 0 && localParentId > 0)
					{
						CSingleLock lockDb(&theApp.m_csDb, TRUE);
						CString csSQL;
						csSQL.Format(_T("UPDATE Main SET lParentID = %d WHERE lID = %d"), localParentId, localId);
						theApp.m_db.execDML(csSQL);
					}
				}

				hasMore = resp["data"].value("has_more", false);
				page++;
			}
			catch (...)
			{
				LogCloudSync(_T("PullGroups: failed to parse page, breaking pagination"));
				bAllPagesOk = false;
				break;
			}
		}

		// 清理已不在服务端存在的群组映射（仅在全部分页成功时执行）
		if (bAllPagesOk)
		{
			CSingleLock lockDb(&theApp.m_csDb, TRUE);
			CppSQLite3Query q = theApp.m_db.execQuery(_T("SELECT remote_id, local_id FROM CloudGroupMap"));
			while (!q.eof())
			{
				std::string remoteId = std::string(CStringA(q.getStringField(_T("remote_id"), _T(""))));
				int localId = q.getIntField(_T("local_id"));
				if (!remoteId.empty() && seenRemoteIds.find(remoteId) == seenRemoteIds.end())
				{
					CString csSQL;
					csSQL.Format(_T("DELETE FROM Main WHERE lID = %d AND bIsGroup = 1"), localId);
					theApp.m_db.execDML(csSQL);
					// Parameterized: remote_id from server
					CppSQLite3Statement stmt = theApp.m_db.compileStatement(
						_T("DELETE FROM CloudGroupMap WHERE remote_id = ?"));
					stmt.bind(1, CString(remoteId.c_str()));
					stmt.execDML();
				}
				q.nextRow();
			}
		}
	}
	catch (...)
	{
		LogCloudSync(_T("PullGroups: unknown error in cleanup"));
	}
}

// ---------------------------------------------------------------------------
// DeleteRemoteGroup: Delete remote group by remote ID
// ---------------------------------------------------------------------------
void CCloudSyncManager::DeleteRemoteGroup(const std::string& remoteGroupId)
{
	if (remoteGroupId.empty()) return;
	try
	{
		auto client = CreateShortTimeoutHttpClient();
		auto res = client ? client->Delete(("/api/v1/groups/" + remoteGroupId).c_str()) : httplib::Result();
		if (res && (res->status == 200 || res->status == 404))
		{
			DeleteRemoteGroupIdMappingByRemote(remoteGroupId);
		}
	}
	catch (const std::exception& e)
	{
		CString err;
		err.Format(_T("DeleteRemoteGroup error: %hs"), e.what());
		LogCloudSync(err);
	}
	catch (...)
	{
		LogCloudSync(_T("DeleteRemoteGroup: unknown error"));
	}
}

// ---------------------------------------------------------------------------
// MarkClipsDontSync: Mark clips as dont-sync on server
// (async: queued to a short-lived worker thread)
// ---------------------------------------------------------------------------
void CCloudSyncManager::MarkClipsDontSync(const std::vector<int>& localClipIds)
{
	if (localClipIds.empty()) return;
	QueueDeleteSyncAction(DSA_DONT_SYNC, localClipIds, -1);
}

void CCloudSyncManager::MarkClipsDontSyncInternal(const std::vector<int>& localClipIds)
{
	if (localClipIds.empty()) return;
	try
	{
		std::vector<std::string> remoteIds;
		for (int localId : localClipIds)
		{
			std::string remoteId = GetRemoteIdByLocalId(localId);
			if (!remoteId.empty())
				remoteIds.push_back(remoteId);
		}

		if (remoteIds.empty()) return;

		{
			CString msg;
			msg.Format(_T("MarkClipsDontSync: sending %d remote IDs to server"), remoteIds.size());
			LogCloudSync(msg);
		}

		nlohmann::json body;
		body["ids"] = remoteIds;

		auto res = PostShortTimeout("/api/v1/clips/batch-dont-sync", body.dump());

		{
			CString msg;
			if (res && res->status == 200)
				msg.Format(_T("MarkClipsDontSync: server notified for %d local clips"), localClipIds.size());
			else
				msg.Format(_T("MarkClipsDontSync: server response status=%d"), res ? res->status : -1);
			LogCloudSync(msg);
		}
	}
	catch (const std::exception& e)
	{
		CString err;
		err.Format(_T("MarkClipsDontSync error: %hs"), e.what());
		LogCloudSync(err);
	}
	catch (...)
	{
		LogCloudSync(_T("MarkClipsDontSync: unknown error"));
	}
}

// ---------------------------------------------------------------------------
// DeleteRemoteClips: Notify server to soft-delete clips by remote ID
// (async: queued to a short-lived worker thread)
// ---------------------------------------------------------------------------
void CCloudSyncManager::DeleteRemoteClips(const std::vector<int>& localClipIds)
{
	if (localClipIds.empty()) return;
	QueueDeleteSyncAction(DSA_DELETE_CLIPS, localClipIds, -1);
}

void CCloudSyncManager::DeleteRemoteClipsInternal(const std::vector<int>& localClipIds)
{
	if (localClipIds.empty()) return;
	try
	{
		std::vector<std::string> remoteIds;
		for (int localId : localClipIds)
		{
			std::string remoteId = GetRemoteIdByLocalId(localId);
			if (!remoteId.empty())
				remoteIds.push_back(remoteId);
		}

		if (remoteIds.empty()) return;

		nlohmann::json body;
		body["ids"] = remoteIds;

		auto res = PostShortTimeout("/api/v1/clips/batch-delete", body.dump());
		if (res && (res->status == 200 || res->status == 404))
		{
			for (int localId : localClipIds)
			{
				try
				{
					CSingleLock lockDb(&theApp.m_csDb, TRUE);
					CString csSQL;
					csSQL.Format(_T("DELETE FROM CloudClipMap WHERE local_id = %d"), localId);
					theApp.m_db.execDML(csSQL);
				}
				catch (...)
				{
					LogCloudSync(_T("DeleteRemoteClips: failed to delete mapping"));
				}
			}
		}
	}
	catch (const std::exception& e)
	{
		CString err;
		err.Format(_T("DeleteRemoteClips error: %hs"), e.what());
		LogCloudSync(err);
	}
	catch (...)
	{
		LogCloudSync(_T("DeleteRemoteClips: unknown error"));
	}
}

// ---------------------------------------------------------------------------
// BuildWsUrl: Convert HTTP(S) server URL to WebSocket URL (H4)
// ---------------------------------------------------------------------------
CString CCloudSyncManager::BuildWsUrl()
{
	CString wsUrl(m_serverUrl);
	wsUrl.Replace(_T("https://"), _T("wss://"));
	wsUrl.Replace(_T("http://"), _T("ws://"));
	// Append WebSocket endpoint path
	if (wsUrl.Right(1) != _T("/"))
		wsUrl += _T("/");
	wsUrl += _T("api/v1/ws");
	return wsUrl;
}

// ---------------------------------------------------------------------------
// StartWebSocket: Launch WebSocket listener thread (H4)
// ---------------------------------------------------------------------------
void CCloudSyncManager::StartWebSocket()
{
	if (m_pWsThread != nullptr)
	{
		LogCloudSync(_T("StartWebSocket: WS thread already running."));
		return;
	}

	EnterCriticalSection(&m_csHttpClient);
	bool hasToken = !m_deviceToken.IsEmpty();
	LeaveCriticalSection(&m_csHttpClient);
	if (!hasToken)
	{
		LogCloudSync(_T("StartWebSocket: no device token, skipping."));
		return;
	}

	m_pWsThread = AfxBeginThread(WsThreadProc, this, THREAD_PRIORITY_NORMAL, 0, CREATE_SUSPENDED);
	if (m_pWsThread == nullptr)
	{
		LogCloudSync(_T("StartWebSocket: failed to create WS thread."));
		return;
	}

	m_pWsThread->m_bAutoDelete = FALSE;
	m_pWsThread->ResumeThread();
	LogCloudSync(_T("StartWebSocket: WS listener thread started."));
}

// ---------------------------------------------------------------------------
// StopWebSocket: Signal WS thread to stop and clean up (H4)
// ---------------------------------------------------------------------------
void CCloudSyncManager::StopWebSocket()
{
	// Force-close WS connection to interrupt blocking read() in WS thread
	EnterCriticalSection(&m_csWsClient);
	if (m_pWsClient != nullptr)
	{
		auto* wsClient = static_cast<httplib::ws::WebSocketClient*>(m_pWsClient);
		if (wsClient->is_open())
		{
			wsClient->close(httplib::ws::CloseStatus::Normal, "Shutdown");
		}
		// Forcibly close the underlying socket to interrupt WS thread's read()
		// If the server doesn't respond to the close frame, wsClient->read()
		// would block for up to 300s (default read timeout), preventing the
		// WS thread from exiting and triggering mtex.cpp:90 assertion on DLL detach.
		wsClient->close_socket();
	}
	LeaveCriticalSection(&m_csWsClient);

	if (m_pWsThread != nullptr)
	{
		// m_hStopEvent is already set by Stop(), WS thread will see it
		DWORD dwWait = WaitForSingleObject(m_pWsThread->m_hThread, 1000);
		if (dwWait == WAIT_OBJECT_0)
		{
			LogCloudSync(_T("StopWebSocket: WS thread exited cleanly."));

			// Thread confirmed dead, safely clean up WS client
			EnterCriticalSection(&m_csWsClient);
			if (m_pWsClient != nullptr)
			{
				auto* wsClient = static_cast<httplib::ws::WebSocketClient*>(m_pWsClient);
				delete wsClient;
				m_pWsClient = nullptr;
			}
			LeaveCriticalSection(&m_csWsClient);

			delete m_pWsThread;
			m_pWsThread = nullptr;
		}
		else
		{
			LogCloudSync(_T("StopWebSocket: WS thread did not exit within 1s, detaching."));
			// Leave CWinThread alive — WaitForAllThreads will wait again and delete it
			// Not deleting m_pWsClient — WS thread may still be accessing it
			// OS will reclaim the memory on process exit
		}
	}
	else
	{
		// No thread, clean up WS client directly
		EnterCriticalSection(&m_csWsClient);
		if (m_pWsClient != nullptr)
		{
			auto* wsClient = static_cast<httplib::ws::WebSocketClient*>(m_pWsClient);
			delete wsClient;
			m_pWsClient = nullptr;
		}
		LeaveCriticalSection(&m_csWsClient);
	}

	InterlockedExchange(&m_wsReconnectDelay, 1000);
}

// ---------------------------------------------------------------------------
// WsThreadProc: WebSocket listener thread (H4)
// Connects to the server, listens for real-time events, signals sync on
// "clip_added" messages. Reconnects with exponential backoff on disconnect.
// ---------------------------------------------------------------------------
UINT CCloudSyncManager::WsThreadProc(LPVOID pParam)
{
	auto* pThis = static_cast<CCloudSyncManager*>(pParam);
	if (pThis == nullptr)
		return 1;

	LogCloudSync(_T("WsThreadProc: WebSocket listener started."));

	while (true)
	{
		// Check stop event before attempting connection
		if (WaitForSingleObject(pThis->m_hStopEvent, 0) == WAIT_OBJECT_0)
			break;

		// Build WebSocket URL
		CString wsUrlCStr = pThis->BuildWsUrl();
		CStringA wsUrlA(wsUrlCStr);
		std::string wsUrl(wsUrlA.GetString());

		// Prepare auth headers: the server accepts the device token as a bearer
		// credential. Read it fresh rather than using the cached member: the sync
		// thread may have refreshed it while this thread was backing off.
		CStringA wsTokenA = CGetSetOptions::GetCloudDeviceToken();
		std::string token(wsTokenA.GetString());
		httplib::Headers headers = {
			{"Authorization", "Bearer " + token}
		};

		auto* wsClient = new httplib::ws::WebSocketClient(wsUrl, headers);
		EnterCriticalSection(&pThis->m_csWsClient);
		pThis->m_pWsClient = wsClient;
		LeaveCriticalSection(&pThis->m_csWsClient);

		if (!wsClient->is_valid())
		{
			LogCloudSync(_T("WsThreadProc: invalid WS URL, retrying later."));
			EnterCriticalSection(&pThis->m_csWsClient);
			bool bAlreadyCleanedUp = (pThis->m_pWsClient == nullptr);
			pThis->m_pWsClient = nullptr;
			LeaveCriticalSection(&pThis->m_csWsClient);
			if (!bAlreadyCleanedUp)
				delete wsClient;
			LONG curDelay1 = pThis->m_wsReconnectDelay;
			if (WaitForSingleObject(pThis->m_hStopEvent, curDelay1) == WAIT_OBJECT_0)
				return 0;
			LONG newDelay1 = min(curDelay1 * 2, 30000L);
			InterlockedCompareExchange(&pThis->m_wsReconnectDelay, newDelay1, curDelay1);
			continue;
		}

		// Connect to server
		if (!wsClient->connect())
		{
			CString msg;
			msg.Format(_T("WsThreadProc: connection failed, retrying in %d ms"), pThis->m_wsReconnectDelay);
			LogCloudSync(msg);
			// A rejected handshake is usually an expired access token: try the
			// refresh token so the next attempt carries a live credential.
			if (CCloudAuth::TryRefreshToken())
				LogCloudSync(_T("WsThreadProc: access token refreshed for reconnect."));
			EnterCriticalSection(&pThis->m_csWsClient);
			bool bAlreadyCleanedUp = (pThis->m_pWsClient == nullptr);
			pThis->m_pWsClient = nullptr;
			LeaveCriticalSection(&pThis->m_csWsClient);
			if (!bAlreadyCleanedUp)
				delete wsClient;
			LONG curDelay2 = pThis->m_wsReconnectDelay;
			if (WaitForSingleObject(pThis->m_hStopEvent, curDelay2) == WAIT_OBJECT_0)
				return 0;
			LONG newDelay2 = min(curDelay2 * 2, 30000L);
			InterlockedCompareExchange(&pThis->m_wsReconnectDelay, newDelay2, curDelay2);
			continue;
		}

		// Connected successfully — reset backoff
		InterlockedExchange(&pThis->m_wsReconnectDelay, 1000);
		LogCloudSync(_T("WsThreadProc: connected to WebSocket server."));

		// Read loop
		while (true)
		{
			// Non-blocking check for stop event
			if (WaitForSingleObject(pThis->m_hStopEvent, 0) == WAIT_OBJECT_0)
			{
				LogCloudSync(_T("WsThreadProc: stop event received, exiting."));
				break;
			}

			std::string msg;
			auto result = wsClient->read(msg);

			if (result == httplib::ws::ReadResult::Text)
			{
				pThis->OnWsMessage(msg);
			}
			else if (result == httplib::ws::ReadResult::Fail)
			{
				LogCloudSync(_T("WsThreadProc: connection lost, will reconnect."));
				break;
			}
			// Binary messages are ignored
		}

		// Close connection gracefully
		if (wsClient->is_open())
		{
			wsClient->close(httplib::ws::CloseStatus::Normal, "Client shutting down");
		}
		EnterCriticalSection(&pThis->m_csWsClient);
		bool bAlreadyCleanedUp = (pThis->m_pWsClient == nullptr);
		pThis->m_pWsClient = nullptr;
		LeaveCriticalSection(&pThis->m_csWsClient);
		if (!bAlreadyCleanedUp)
			delete wsClient;

		// Check stop before reconnecting
		if (WaitForSingleObject(pThis->m_hStopEvent, 0) == WAIT_OBJECT_0)
			break;

		// Exponential backoff before reconnection
		CString msg;
		msg.Format(_T("WsThreadProc: reconnecting in %d ms"), pThis->m_wsReconnectDelay);
		LogCloudSync(msg);
		LONG curDelay = pThis->m_wsReconnectDelay;
		if (WaitForSingleObject(pThis->m_hStopEvent, curDelay) == WAIT_OBJECT_0)
			return 0;
		LONG newDelay = min(curDelay * 2, 30000L);
		InterlockedCompareExchange(&pThis->m_wsReconnectDelay, newDelay, curDelay);
	}

	LogCloudSync(_T("WsThreadProc: WebSocket listener exiting."));
	return 0;
}

// ---------------------------------------------------------------------------
// OnWsMessage: Handle incoming WebSocket message (H4)
// Parses message, triggers sync on "clip_added" events
// ---------------------------------------------------------------------------
void CCloudSyncManager::OnWsMessage(const std::string& msg)
{
	try
	{
		json j = json::parse(msg);
		std::string type = j.value("type", "");

		if (type == "clip_added" || type == "clips_added" || type == "clips_deleted")
		{
			// P2-1 FIX: Ignore broadcasts that originated from this device
			// (mirrored push/delete) to avoid redundant sync cycles.
			BOOL bOwnBroadcast = FALSE;
			if (j.contains("data") && j["data"].is_object())
			{
				if (type == "clip_added")
				{
					std::string devId = j["data"].value("device_id", "");
					bOwnBroadcast = (!devId.empty() && devId == std::string(m_deviceId));
				}
				else if (type == "clips_added" && j["data"].contains("clips") && j["data"]["clips"].is_array())
				{
					for (const auto& c : j["data"]["clips"])
					{
						if (c.is_object() && c.value("device_id", "") == std::string(m_deviceId))
						{
							bOwnBroadcast = TRUE;
							break;
						}
					}
				}
				else if (type == "clips_deleted")
				{
					std::string devId = j["data"].value("device_id", "");
					bOwnBroadcast = (!devId.empty() && devId == std::string(m_deviceId));
				}
			}
			if (bOwnBroadcast)
			{
				LogCloudSync(_T("OnWsMessage: ignoring broadcast from this device."));
				return;
			}

			// P0-C FIX: deletions are now also broadcast; any remote change
			// (added, updated or deleted) triggers a sync so local state stays fresh.
			LogCloudSync(_T("OnWsMessage: clip/clips_added/clips_deleted received, triggering sync."));
			SetEvent(m_hWsTrigger);
		}
		else if (type == "connected")
		{
			LogCloudSync(_T("OnWsMessage: connected to server (initial handshake)."));
		}
		else if (type == "ping")
		{
			// Server sent ping; httplib handles pong internally, no action needed
		}
		else if (type == "goaway")
		{
			LogCloudSync(_T("OnWsMessage: server requested disconnect (goaway)."));
		}
		else
		{
			CString msg;
			msg.Format(_T("OnWsMessage: unhandled message type '%hs'"), type.c_str());
			LogCloudSync(msg);
		}
	}
	catch (const json::parse_error& e)
	{
		CString err;
		err.Format(_T("OnWsMessage: JSON parse error: %hs"), e.what());
		LogCloudSync(err);
	}
	catch (...)
	{
		LogCloudSync(_T("OnWsMessage: unknown error"));
	}
}

void CCloudSyncManager::TriggerQuickSync()
{
	EnterCriticalSection(&m_csSync);
	BOOL bShouldSync = (m_pSyncThread != nullptr && m_hStopEvent != nullptr);
	if (bShouldSync)
	{
		m_nActiveQuickSyncThreads++;
	}
	LeaveCriticalSection(&m_csSync);

	if (!bShouldSync)
	{
		LogCloudSync("TriggerQuickSync: sync not running.");
		return;
	}

	QuickSyncContext* ctx = new QuickSyncContext;
	ctx->pManager = this;
	ctx->pCounter = &m_nActiveQuickSyncThreads;
	ctx->pCS = &m_csSync;
	ctx->hStopEvent = m_hStopEvent;

	if (AfxBeginThread(QuickSyncThreadProc, ctx) == nullptr)
	{
		LogCloudSync("TriggerQuickSync: failed to spawn quick-push thread.");
		EnterCriticalSection(&m_csSync);
		m_nActiveQuickSyncThreads--;
		LeaveCriticalSection(&m_csSync);
		delete ctx;
	}
	else
	{
		LogCloudSync("TriggerQuickSync: spawned quick-push thread.");
	}
}

void CCloudSyncManager::OnGroupDeleted(int localGroupId)
{
	if (localGroupId <= 0) return;
	QueueDeleteSyncAction(DSA_DELETE_GROUP, std::vector<int>(), localGroupId);
}

void CCloudSyncManager::OnGroupDeletedInternal(int localGroupId)
{
	LogCloudSync(_T("OnGroupDeleted: notifying server and removing group mapping."));
	try
	{
		// Notify server about the deletion
		std::string remoteGroupId = GetRemoteGroupIdByLocalId(localGroupId);
		if (!remoteGroupId.empty())
		{
			DeleteRemoteGroup(remoteGroupId);
		}
		DeleteRemoteGroupIdMapping(localGroupId);
		TriggerQuickSync();
	}
	catch (const std::exception& e)
	{
		CString err;
		err.Format(_T("OnGroupDeleted error: %hs"), e.what());
		LogCloudSync(err);
	}
	catch (...)
	{
		LogCloudSync(_T("OnGroupDeleted: unknown error"));
	}
}
