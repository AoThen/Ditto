// GroupTree.cpp : implementation file
//

#include "stdafx.h"
#include "cp_main.h"
#include "GroupTree.h"
#include "ActionEnums.h"

#ifdef _DEBUG
#define new DEBUG_NEW
#undef THIS_FILE
static char THIS_FILE[] = __FILE__;
#endif

/////////////////////////////////////////////////////////////////////////////
// CGroupTree

CGroupTree::CGroupTree()
{
	m_bHide = true;
	m_selectedFolderID = -1;
	m_bSendAllready = false;
	m_showRightClickMenu = false;	
}

CGroupTree::~CGroupTree()
{
}


BEGIN_MESSAGE_MAP(CGroupTree, CTreeCtrl)
	//{{AFX_MSG_MAP(CGroupTree)
	ON_WM_CREATE()
	ON_NOTIFY_REFLECT(TVN_SELCHANGED, OnSelchanged)
	ON_NOTIFY_REFLECT(NM_RCLICK, OnRclickQuickPaste)
	ON_WM_KILLFOCUS()
	ON_WM_ACTIVATE()
	ON_NOTIFY_REFLECT(NM_DBLCLK, OnDblclk)
	ON_NOTIFY_REFLECT(TVN_KEYDOWN, OnKeydown)
	ON_WM_RBUTTONDOWN()
	//}}AFX_MSG_MAP
	ON_COMMAND(ID_MENU_NEWGROUP32896, &CGroupTree::OnMenuNewgroup32896)
	ON_COMMAND(ID_MENU_DELETEGROUP, &CGroupTree::OnMenuDeletegroup)
	ON_COMMAND(ID_MENU_DONTSYNC_CLIP, &CGroupTree::OnMenuDontsync)
	ON_COMMAND(ID_MENU_PROPERTIES32898, &CGroupTree::OnMenuProperties32898)
	ON_UPDATE_COMMAND_UI(ID_MENU_NEWGROUP32896, &CGroupTree::OnUpdateMenuNewgroup32896)
	ON_UPDATE_COMMAND_UI(ID_MENU_DELETEGROUP, &CGroupTree::OnUpdateMenuDeletegroup)
	ON_UPDATE_COMMAND_UI(ID_MENU_DONTSYNC_CLIP, &CGroupTree::OnUpdateMenuDontsync)
	ON_UPDATE_COMMAND_UI(ID_MENU_PROPERTIES32898, &CGroupTree::OnUpdateMenuProperties32898)
	ON_WM_INITMENUPOPUP() 
END_MESSAGE_MAP()


/////////////////////////////////////////////////////////////////////////////
// CGroupTree message handlers

BOOL CGroupTree::Create(LPCTSTR lpszClassName, LPCTSTR lpszWindowName, DWORD dwStyle, const RECT& rect, CWnd* pParentWnd, UINT nID, CCreateContext* pContext) 
{
	
	return CWnd::Create(lpszClassName, lpszWindowName, dwStyle, rect, pParentWnd, nID, pContext);
}

int CGroupTree::OnCreate(LPCREATESTRUCT lpCreateStruct) 
{
	if (CTreeCtrl::OnCreate(lpCreateStruct) == -1)
		return -1;

	CImageList iml;
	iml.Create(18, 16, ILC_COLOR | ILC_MASK, 0, 1);

	m_bmClosedFolder.LoadBitmap(IDB_CLOSED_FOLDER);
	iml.Add(&m_bmClosedFolder, RGB(255, 0, 0));

	m_bmOpenFolder.LoadBitmap(IDB_CLOSED_FOLDER);
	iml.Add(&m_bmOpenFolder, RGB(255, 0, 0));
	

	//Hand the image list over to the member m_imageList (its destructor frees
	//the HIMAGELIST) instead of Detach()ing a local object, which leaked the
	//list every time this control was created
	m_imageList.Attach(iml.Detach());

	SetImageList(&m_imageList, TVSIL_NORMAL);

	m_actions.AddAccel(ActionEnums::NEWGROUP, ACCEL_MAKEKEY(VK_F7, HOTKEYF_CONTROL));
	m_actions.AddAccel(ActionEnums::CLIP_PROPERTIES, ACCEL_MAKEKEY(VK_RETURN, HOTKEYF_ALT));
	m_actions.AddAccel(ActionEnums::DELETE_SELECTED, VK_DELETE);

	

	return 0;
}

BOOL CGroupTree::PreTranslateMessage(MSG *pMsg)
{
	if(CheckActions(pMsg))
	{
		return TRUE;
	}

	return CTreeCtrl::PreTranslateMessage(pMsg);
}

bool CGroupTree::CheckActions(MSG * pMsg) 
{
	bool ret = false;
	CAccel a;

	if (m_actions.OnMsg(pMsg, a))
	{
		ret = DoAction(a.Cmd);
	}   

	return ret;
}

bool CGroupTree::DoAction(DWORD actionId)
{
	bool ret = false;

	switch (actionId)
	{
	case ActionEnums::NEWGROUP:
		ret = DoActionNewGroup();
		break;
	case ActionEnums::DELETE_SELECTED:
		ret = DoActionDeleteSelected();
		break;
	case ActionEnums::CLIP_PROPERTIES:
		ret = DoActionClipProperties();
		break;
	}

	return ret;
}

bool CGroupTree::DoActionNewGroup()
{
	HTREEITEM hItem = GetSelectedItem();
	if (hItem)
	{
		int id = (int) GetItemData(hItem);
		::PostMessage(m_NotificationWnd, NM_NEW_GROUP, id, 0);	
		return true;
	}

	return false;
}

bool CGroupTree::DoActionDeleteSelected()
{
	HTREEITEM hItem = GetSelectedItem();
	if (hItem)
	{
		int id = (int) GetItemData(hItem);
		if (id >= 0)
		{
			::PostMessage(m_NotificationWnd, NM_DELETE_ID, id, 0);
			return true;
		}
	}

	return false;
}

bool CGroupTree::DoActionClipProperties()
{
	HTREEITEM hItem = GetSelectedItem();
	if (hItem)
	{
		int id = (int) GetItemData(hItem);
		if (id >= 0)
		{
			::PostMessage(m_NotificationWnd, NM_SHOW_PROPERTIES, id, 0);
			return true;
		}
	}
	return false;
}

bool CGroupTree::DoActionToggleDontSync()
{
	HTREEITEM hItem = GetSelectedItem();
	if (!hItem) return false;

	int groupId = (int)GetItemData(hItem);
	if (groupId <= 0) return false;

	bool isDontSync = false;
	try
	{
		CppSQLite3Query q = theApp.m_db.execQueryEx(_T("SELECT lDontSync FROM Main WHERE lID = %d"), groupId);
		if (!q.eof())
			isDontSync = q.getIntField(_T("lDontSync")) > 0;
	}
	CATCH_SQLITE_EXCEPTION

	if (!isDontSync)
	{
		CString msg;
		msg.Format(theApp.m_Language.GetString("GroupDontSyncConfirm",
			_T("This will also mark all sub-groups and content under this group as not synced. Are you sure?")));
		if (AfxMessageBox(msg, MB_YESNO | MB_ICONQUESTION) != IDYES)
			return false;

		try
		{
			theApp.m_db.execDMLEx(_T("WITH RECURSIVE descendants AS (")
				_T("SELECT lID, bIsGroup FROM Main WHERE lParentID = %d ")
				_T("UNION ALL ")
				_T("SELECT m.lID, m.bIsGroup FROM Main m JOIN descendants d ON m.lParentID = d.lID) ")
				_T("UPDATE Main SET lDontSync = 1 WHERE lID IN (SELECT lID FROM descendants) OR lID = %d"),
				groupId, groupId);

		}
		CATCH_SQLITE_EXCEPTION

		// Collect all descendant IDs for cloud sync notification
		std::vector<int> affectedIds;
		affectedIds.push_back(groupId);
		try
		{
			CppSQLite3Query q = theApp.m_db.execQueryEx(
				_T("WITH RECURSIVE descendants AS (")
				_T("SELECT lID FROM Main WHERE lParentID = %d ")
				_T("UNION ALL ")
				_T("SELECT m.lID FROM Main m JOIN descendants d ON m.lParentID = d.lID) ")
				_T("SELECT lID FROM descendants"),
				groupId);
			while (!q.eof())
			{
				affectedIds.push_back(q.getIntField(_T("lID")));
				q.nextRow();
			}
		}
		CATCH_SQLITE_EXCEPTION

		Log(StrF(_T("GroupTree DoActionToggleDontSync: groupId=%d, affected=%d clips, set lDontSync=1"), groupId, (int)affectedIds.size()));

		try
		{
			theApp.m_CloudSyncManager.MarkClipsDontSync(affectedIds);
			theApp.m_CloudSyncManager.TriggerQuickSync();
		}
		catch (std::exception& e)
		{
			Log(StrF(_T("MarkClipsDontSync/TriggerQuickSync failed (non-fatal): %hs"), e.what()));
		}
		catch (...)
		{
			Log(_T("MarkClipsDontSync/TriggerQuickSync failed (non-fatal): unknown exception"));
		}
	}
	else
	{
		try
		{
			theApp.m_db.execDMLEx(_T("UPDATE Main SET lDontSync = 0 WHERE lID = %d"), groupId);

		Log(StrF(_T("GroupTree DoActionToggleDontSync: groupId=%d, set lDontSync=0"), groupId));
		}
		CATCH_SQLITE_EXCEPTION
	}

	theApp.RefreshView();
	return true;
}

void CGroupTree::FillTree()
{	
	this->SetBkColor(CGetSetOptions::m_Theme.GroupTreeBG());
	this->SetTextColor(CGetSetOptions::m_Theme.GroupTreeText());

	DeleteAllItems();
	m_bSendAllready = false;

	HTREEITEM hItem = InsertItem(theApp.m_Language.GetString("GroupNoGroup", "-No Group-"), TVI_ROOT);
	SetItemData(hItem, -1);

	SetItemState(hItem, TVIS_EXPANDED, TVIS_EXPANDED);

	if(m_selectedFolderID < 0)
		SelectItem(hItem);
	
	FillTree(-1, hItem);
}


void CGroupTree::FillTree(int parentID, HTREEITEM hParent)
{	
	try
	{
		CppSQLite3Query q = theApp.m_db.execQueryEx(_T("SELECT lID, mText FROM Main WHERE bIsGroup = 1 AND lParentID = %d"), parentID);
			
		if(q.eof() == false)
		{
			HTREEITEM hItem;

			while(!q.eof())
			{
				if(q.getIntField(_T("lID")) == m_selectedFolderID)
				{
					hItem = InsertItem(q.getStringField(_T("mText")), 1, 1, hParent);
					SelectItem(hItem);
				}
				else
				{				
					hItem = InsertItem(q.getStringField(_T("mText")), 0, 0, hParent);
				}

				SetItemData(hItem, q.getIntField(_T("lID")));
				
				FillTree(q.getIntField(_T("lID")), hItem);

				q.nextRow();
			}
		}
	}		
	CATCH_SQLITE_EXCEPTION	
}

void CGroupTree::OnSelchanged(NMHDR* pNMHDR, LRESULT* pResult) 
{
	NM_TREEVIEW* pNMTreeView = (NM_TREEVIEW*)pNMHDR;
	
	//*pResult = 0;
}

void CGroupTree::OnKillFocus(CWnd* pNewWnd) 
{
	CTreeCtrl::OnKillFocus(pNewWnd);
}

void CGroupTree::OnActivate(UINT nState, CWnd* pWndOther, BOOL bMinimized) 
{
	CTreeCtrl::OnActivate(nState, pWndOther, bMinimized);
	
	if(m_bHide)
	{
		if (nState == WA_INACTIVE)
		{		
			SendToParent(-1);
		}
	}
}

void CGroupTree::OnDblclk(NMHDR* pNMHDR, LRESULT* pResult) 
{
	HTREEITEM hItem =  GetNextItem(TVI_ROOT, TVGN_CARET);
	if(hItem)
		SendToParent((int)GetItemData(hItem));
			
	*pResult = 1;
}

int CGroupTree::GetSelectedTree()
{
	HTREEITEM hItem =  GetNextItem(TVI_ROOT, TVGN_CARET);
	if(hItem)
		return (int)GetItemData(hItem);

	return -1;
}

void CGroupTree::OnKeydown(NMHDR* pNMHDR, LRESULT* pResult) 
{
	TV_KEYDOWN* pTVKeyDown = (TV_KEYDOWN*)pNMHDR;
	
	switch(pTVKeyDown->wVKey)
	{
	case VK_RETURN:
	{	
		HTREEITEM hItem =  GetNextItem(TVI_ROOT, TVGN_CARET);
		if(hItem)
			SendToParent((int)GetItemData(hItem));
		
		break;
	}
	case VK_ESCAPE:
	{	
		SendToParent(-1);
		break;
	}	
	}
	
	*pResult = 1;
}


void CGroupTree::SendToParent(int parentId)
{
	if(m_bSendAllready == false)
	{
		m_bSendAllready = true;
		::PostMessage(m_NotificationWnd, NM_GROUP_TREE_MESSAGE, parentId, 0);
	}
}

bool CGroupTree::AddNode(CString csText, int id)
{
	HTREEITEM hItem;

	HTREEITEM hParent =  GetNextItem(TVI_ROOT, TVGN_CARET);
	if(hParent == NULL)
		return false;
		
	hItem = InsertItem(csText, 1, 1, hParent);
	SelectItem(hItem);

	SetItemData(hItem, id);

	return true;
}

void CGroupTree::OnRButtonDown(UINT nFlags, CPoint point)
{
	UINT nHitFlags = 0;
	HTREEITEM hClickedItem = HitTest(point, &nHitFlags);

	if (nHitFlags&TVHT_ONITEM)
		if (GetSelectedCount() < 2)
			SelectItem(hClickedItem);

	CTreeCtrl::OnRButtonDown(nFlags, point);
}

UINT CGroupTree::GetSelectedCount() const
{
	// Only visible items should be selected!
	UINT uCount = 0;
	for (HTREEITEM hItem = GetRootItem(); hItem != NULL; hItem = GetNextVisibleItem(hItem))
		if (GetItemState(hItem, TVIS_SELECTED) & TVIS_SELECTED)
			uCount++;

	return uCount;
}

void CGroupTree::OnRclickQuickPaste(NMHDR *pNMHDR, LRESULT *pResult)
{
	if (m_showRightClickMenu == false)
	{
		*pResult = 0;
		return;
	}
	POINT pp;
	CMenu cmPopUp;
	CMenu *cmSubMenu = NULL;

	GetCursorPos(&pp);
	if (cmPopUp.LoadMenu(IDR_MENU_GROUPS) != 0)
	{
		cmSubMenu = cmPopUp.GetSubMenu(0);
		if (!cmSubMenu)
		{
			return;
		}

		theApp.m_Language.UpdateGroupsRightClickMenu(cmSubMenu);
		
		cmSubMenu->TrackPopupMenu(TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RIGHTBUTTON, pp.x, pp.y, this, NULL);
	}

	*pResult = 0;
}

void CGroupTree::OnMenuNewgroup32896()
{
	DoAction(ActionEnums::NEWGROUP);
}


void CGroupTree::OnMenuDeletegroup()
{
	DoAction(ActionEnums::DELETE_SELECTED);
}

void CGroupTree::OnMenuDontsync()
{
	DoActionToggleDontSync();
}

void CGroupTree::OnMenuProperties32898()
{
	DoAction(ActionEnums::CLIP_PROPERTIES);
}

void CGroupTree::OnUpdateMenuNewgroup32896(CCmdUI *pCmdUI)
{
	UpdateMenuShortCut(pCmdUI, ActionEnums::NEWGROUP);
}

void CGroupTree::OnUpdateMenuDeletegroup(CCmdUI *pCmdUI)
{
	UpdateMenuShortCut(pCmdUI, ActionEnums::DELETE_SELECTED);	
}

void CGroupTree::OnUpdateMenuDontsync(CCmdUI *pCmdUI)
{
	if (!pCmdUI->m_pMenu)
		return;

	HTREEITEM hItem = GetSelectedItem();
	if (hItem)
	{
		int id = (int)GetItemData(hItem);
		if (id > 0)
		{
			try
			{
				CppSQLite3Query q = theApp.m_db.execQueryEx(_T("SELECT lDontSync FROM Main WHERE lID = %d"), id);
				if (!q.eof() && q.getIntField(_T("lDontSync")) > 0)
				{
					pCmdUI->SetCheck(1);
					return;
				}
			}
			CATCH_SQLITE_EXCEPTION
		}
	}
	pCmdUI->SetCheck(0);
}

void CGroupTree::OnUpdateMenuProperties32898(CCmdUI *pCmdUI)
{
	UpdateMenuShortCut(pCmdUI, ActionEnums::CLIP_PROPERTIES);	
}

void CGroupTree::UpdateMenuShortCut(CCmdUI *pCmdUI, DWORD action)
{
	if(pCmdUI == NULL ||
		pCmdUI->m_pMenu == NULL)
	{
		return;
	}

	CString cs;
	pCmdUI->m_pMenu->GetMenuString(pCmdUI->m_nID, cs, MF_BYCOMMAND);
	CString shortcutText = m_actions.GetCmdKeyText(action);
	if(shortcutText != _T("") &&
		cs.Find("\t" + shortcutText) < 0)
	{
		cs += "\t";
		cs += shortcutText;
		pCmdUI->SetText(cs);
	}
}

void CGroupTree::OnInitMenuPopup(CMenu *pPopupMenu, UINT nIndex,BOOL bSysMenu)
{
	OnInitMenuPopupEx(pPopupMenu, nIndex, bSysMenu, this);
}