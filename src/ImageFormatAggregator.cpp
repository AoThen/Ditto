#include "stdafx.h"
#include ".\ImageFormatAggregator.h"
#include "Misc.h"
#include "shared\Tokenizer.h"
#include "BitmapHelper.h"

CImageFormatAggregator::CImageFormatAggregator(BOOL horizontally)
{
	m_horizontally = horizontally;
}

CImageFormatAggregator::~CImageFormatAggregator(void)
{
}

bool CImageFormatAggregator::AddClip(LPVOID lpData, int nDataSize, int nPos, int nCount, UINT cfType)
{
	HGLOBAL hGlobal = ::NewGlobalP(lpData, nDataSize);
	
	CClipFormat data(cfType, hGlobal);
	m_images.Add(data);

	return true;
}

HGLOBAL CImageFormatAggregator::GetHGlobal()
{
	CBitmap bitmap;

	HWND hActiveWnd = GetActiveWindow();
	HDC hDC = ::GetDC(hActiveWnd);
	if (hDC == NULL)
	{
		return NULL;
	}

	if (CBitmapHelper::GetCBitmap(m_images, CDC::FromHandle(hDC), &bitmap, m_horizontally) == FALSE)
	{
		::ReleaseDC(hActiveWnd, hDC);
		bitmap.DeleteObject();
		return NULL;
	}

	// The compatible bitmap outlives the DC; release it before converting.
	::ReleaseDC(hActiveWnd, hDC);

	int count = (int)m_images.GetCount();
	for (int i = 0; i < count; i++)
	{
		CClipFormat clip = m_images[i];
		clip.AutoDeleteData(true);
		clip.Free();
	}

	HPALETTE hPal = NULL;
	auto returnHGlobal = CBitmapHelper::hBitmapToDIB((HBITMAP)bitmap, BI_RGB, hPal);

	bitmap.DeleteObject();

	return returnHGlobal;
}