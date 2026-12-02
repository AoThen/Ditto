
#if !defined(AFX_CP_GUI_GLOBALS__FBCDED09_A6F2_47EB_873F_50A746EBC86B__INCLUDED_)
#define AFX_CP_GUI_H__FBCDED09_A6F2_47EB_873F_50A746EBC86B__INCLUDED_

#if _MSC_VER > 1000
#pragma once
#endif // _MSC_VER > 1000

#include "shared\ArrayEx.h"
#include <vector>
#include <new>

#define VK_MOUSE_CLICK 0x01
#define VK_MOUSE_DOUBLE_CLICK 0x02
#define VK_MOUSE_RIGHT_CLICK 0x03
#define VK_MOUSE_MIDDLE_CLICK 0x04

#define UPDATE_AFTER_PASTE_SELECT_CLIP 0x1
#define UPDATE_CLIP_DESCRIPTION 0x2

#define REMOTE_CLIP_ADD_TO_CLIPBOARD 0x1
#define REMOTE_CLIP_MANUAL_SEND 0x2


//Handle foreign keyboards pressing ALT_GR (right alt), this simulates a control press
//http://compgroups.net/comp.os.programmer.win32/alt-gr-key-and-left-ctrl/2840252
#define CONTROL_PRESSED ((::GetKeyState(VK_CONTROL) & 0x8000) && (((GetKeyState(VK_RMENU) < 0) && (GetKeyState(VK_LCONTROL) < 0)) == FALSE))

#define ONE_MINUTE				60000
#define ONE_HOUR				3600000
#define ONE_DAY					86400000

class CopyReasonEnum
{
public:
	enum CopyReason
	{ 
		COPY_TO_UNKOWN,
		COPY_TO_GROUP,
		COPY_TO_BUFFER,
		COPY_FROM_TOOLTIP
	};
};

#define INVALID_STICKY	-(2147483647)

#define CATCH_SQLITE_EXCEPTION		\
	catch (CppSQLite3Exception& e)	\
    {								\
		Log(StrF(_T("SQLITE Exception %d - %s"), e.errorCode(), e.errorMessage()));	\
		ASSERT(FALSE);				\
    }								\
	catch (std::bad_alloc&)			\
	{								\
		Log(_T("CATCH_SQLITE_EXCEPTION: std::bad_alloc"));	\
		ASSERT(FALSE);				\
	}								\
	catch (...)						\
	{								\
		Log(_T("CATCH_SQLITE_EXCEPTION: unknown exception"));	\
		ASSERT(FALSE);				\
	}

#define CATCH_SQLITE_EXCEPTION_AND_RETURN(bRet)		\
	catch (CppSQLite3Exception& e)	\
    {								\
		Log(StrF(_T("SQLITE Exception %d - %s"), e.errorCode(), e.errorMessage()));	\
		ASSERT(FALSE);				\
		return bRet;				\
    }								\
	catch (std::bad_alloc&)			\
	{								\
		Log(_T("CATCH_SQLITE_EXCEPTION: std::bad_alloc"));	\
		ASSERT(FALSE);				\
		return bRet;				\
	}								\
	catch (...)						\
	{								\
		Log(_T("CATCH_SQLITE_EXCEPTION: unknown exception"));	\
		ASSERT(FALSE);				\
		return bRet;				\
	}
	
#define	FIX_PATH(strPath) \
{ \
	size_t _len = strlen(strPath); \
	if (_len > 0 && strPath[_len-1] != '\\' && strPath[_len-1] != '/') \
		strcat_s(strPath, _len + 2, "\\"); \
}

#define	FIX_CSTRING_PATH(csPath) \
{ \
	if(csPath.IsEmpty() == FALSE && csPath.GetAt(csPath.GetLength()-1) != '\\' && csPath.GetAt(csPath.GetLength()-1) != '/') \
	csPath += "\\"; \
}

#include "DatabaseUtilities.h"

CString GetIPAddress();
CString GetComputerName();

#define FUNC		__FUNCTION__
#define FUNCSIG		__FUNCSIG__
void AppendToFile(const TCHAR* fn, const TCHAR *msg);
#define Log(msg) log(msg, false, __FILE__, __LINE__)
#define LogClip(msg) logclip(msg, false, __FILE__, __LINE__)
void logclip(const TCHAR* msg, bool bFromSendRecieve = false, CString csFile = _T(""), long lLine = -1);
void log(const TCHAR* msg, bool bFromSendRecieve = false, CString csFile = _T(""), long lLine = -1);

double IdleSeconds();

#define LogSendRecieveInfo(cs) logsendrecieveinfo(cs, __FILE__, __LINE__);
void logsendrecieveinfo(CString cs, CString csFile = _T(""), long lLine = -1);

// Cloud sync logging: routes through log() so it reaches both Ditto.log and OutputDebugString
#define LogCloudSync(msg) logcloudsync(msg, __FILE__, __LINE__)
void logcloudsync(const TCHAR* msg, CString csFile = _T(""), long lLine = -1);
#ifdef _UNICODE
// Narrow-string overload (Unicode-only; would collide with the TCHAR overload in an ANSI build)
void logcloudsync(const char* msg, CString csFile = _T(""), long lLine = -1);
#endif

// Utility Functions
CString StrF(const TCHAR * pszFormat, ...);

CString GetWndText( HWND hWnd );
// returns true if the given window is owned by this process
bool IsAppWnd( HWND hWnd );

// Global Memory Helper Functions
BOOL IsValid(HGLOBAL hGlobal);
void CopyToGlobalHP(HGLOBAL hDest, LPVOID pBuf, SIZE_T ulBufLen);
void CopyToGlobalHH(HGLOBAL hDest, HGLOBAL hSource, SIZE_T ulBufLen);
HGLOBAL NewGlobalP(LPVOID pBuf, SIZE_T nLen);
HGLOBAL NewGlobalH(HGLOBAL hSource, SIZE_T nLen);
HGLOBAL NewGlobal(SIZE_T nLen);

int GetScreenWidth();
int GetScreenHeight();

std::vector<CLIPFORMAT> GetSystemClipFormats();
CLIPFORMAT GetFormatID(LPCTSTR cbName);
CString GetFormatName(CLIPFORMAT cbType);

CString GetFilePath(CString csFullPath);
CString GetFileName(CString csFileName);

BOOL EnsureWindowVisible(CRect *pcrRect);

CRect DefaultMonitorRect();
CRect MonitorRectFromRect(CRect rect);

CRect CenterRect(CRect startingRect);
CRect CenterRectFromRect(CRect startingRect, CRect outerRect);

__int64 GetLastWriteTime(const CString &csFile);


//Message to the main window to show icon or not
#define WM_SHOW_TRAY_ICON		WM_USER + 200
#define WM_SETCONNECT			WM_USER + 201
#define WM_CV_IS_CONNECTED		WM_USER + 202
#define WM_CLOSE_APP			WM_USER + 204
#define WM_REFRESH_VIEW			WM_USER + 205
#define WM_CLIPBOARD_COPIED		WM_USER + 206
#define WM_ADD_TO_DATABASE_FROM_SOCKET		WM_USER + 207
#define WM_SEND_RECIEVE_ERROR	WM_USER + 208
#define WM_FOCUS_CHANGED		WM_USER + 209
#define WM_CV_GETCONNECT		WM_USER + 211
#define WM_EDIT_WND_CLOSING		WM_USER	+ 212
#define WM_SET_CONNECTED		WM_USER	+ 213
#define WM_LOAD_ClIP_ON_CLIPBOARD		WM_USER	+ 214
//defined in tray icon #define WM_CUSTOMIZE_TRAY_MENU	WM_USER + 215
//defined in tray icon #define WM_TRAY_MENU_MOUSE_MOVE	WM_USER + 216
#define WM_RELOAD_CLIP_IN_UI	WM_USER	+ 217
#define WM_GLOBAL_CLIPS_CLOSED	WM_USER	+ 218
#define WM_OPTIONS_CLOSED	WM_USER	+ 219
#define WM_SHOW_OPTIONS	WM_USER	+ 220
#define WM_DELETE_CLIPS_CLOSED	WM_USER	+ 221
#define WM_OPEN_CLOSE_WINDOW WM_USER + 222
#define WM_SAVE_CLIPBOARD WM_USER + 223
#define WM_READD_TASKBAR_ICON WM_USER + 224
#define WM_REOPEN_DATABASE WM_USER + 225
#define WM_SHOW_MSG_WINDOW WM_USER + 226
#define WM_SHOW_DITTO_GROUP WM_USER + 227
#define WM_PLAIN_TEXT_PASTE WM_USER + 228
#define WM_SHOW_ERROR_MSG	WM_USER + 229
#define WM_RESTORE_DB	WM_USER + 230
#define WM_BACKUP_DB	WM_USER + 231
#define WM_REFRESH_FOOTER WM_USER + 232
#define WM_PASTE_CLIP WM_USER + 233
#define WM_EDIT_CLIP WM_USER + 234
#define WM_OCR_COMPLETED WM_USER + 235
#define WM_OCR_BATCH_DONE WM_USER + 236


#if !defined(_BITSET_)
#	include <bitset>
#endif // !defined(_BITSET_)

long NewGroupID(int parentID = 0, CString text = "", CString description = _T(""));
BOOL DeleteAllIDs();
BOOL DeleteFormats(int parentID, ARRAY& formatIDs);

__inline BOOL FileExists(LPCTSTR pszFile)
{ 
	return (GetFileAttributes(pszFile) != 0xffffffff); 
}

BOOL IsVista();

void DeleteDittoTempFiles(BOOL checkFileLastAccess);
void DeleteFolderFiles(CString csDir, BOOL checkFileLastAccess, CTimeSpan lastAccessOffset);

__int64 FileSize(const TCHAR *fileName);

int FindNoCaseAndInsert(CString& mainStr, CString& findStr, CString preInsert, CString postInsert, int linesPerRow);
void TruncateTextToMatchLine(CString& mainStr, int firstMatchPos, int linesPerRow);

void OnInitMenuPopupEx(CMenu *pPopupMenu, UINT nIndex, BOOL bSysMenu, CWnd *pWnd);

CString InternetEncode(CString text);

CString GetProcessName(HWND hWnd, DWORD processId = 0);

void DeleteParamFromRTF(CStringA &test, CStringA find, bool searchForTrailingDigits);

bool RemoveRTFSection(CStringA &str, CStringA section);

CString NewGuidString();

CString FolderPath(int folderId);

CString TopLevelWindowText(DWORD pid);

// 使用延迟渲染且对重复读取敏感的复制源应用（如 PowerPoint），需收敛剪贴板访问
bool IsDelayedRenderGuardApp(CString activeApp);

// 粘贴目标是否为终端类应用（meatshell / MobaXterm 等），需剥离 ANSI 转义序列
bool IsTerminalPasteTarget(CString processName);

BOOL DarkAppWindows10Setting();
DWORD Windows10AccentColor();

BOOL BackupDbPrompt(HWND hwnd);
BOOL RestoreDbPrompt(HWND hwnd);

int WordCount(const CString& text);

class VersionInfo
{
public:
	int Major;
	int Minor;
	int Revision;
	int Build;
};

VersionInfo GetRunningVersion();
CString GetVersionString(VersionInfo version);

#endif // !defined(AFX_CP_GUI_GLOBALS__FBCDED09_A6F2_47EB_873F_50A746EBC86B__INCLUDED_)
