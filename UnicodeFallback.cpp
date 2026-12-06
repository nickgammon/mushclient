// UnicodeFallback.cpp
//
// Draws characters that the output font cannot show (emoji, CJK in a Western
// font, symbols, characters beyond U+FFFF) using DirectWrite, which picks a
// font that has them, shapes emoji sequences (skin tones, joined families,
// flags) and draws colour emoji.
//
// Only the clusters that need it are drawn this way: everything the output
// font can show is still drawn by GDI exactly as before. Each fallback cluster
// is drawn into the cells the column grid gives it, centred, and shrunk if
// its glyph is wider than those cells, so alignment is never affected.
//
// DirectWrite is loaded at run time. If it is not available (or anything
// fails) the caller falls back to plain GDI drawing.

#include "stdafx.h"
#include <dwrite.h>
#include <dwrite_2.h>

#ifndef LOCALE_NAME_MAX_LENGTH
  #define LOCALE_NAME_MAX_LENGTH 85
#endif

#ifndef DWRITE_E_NOCOLOR
  #define DWRITE_E_NOCOLOR ((HRESULT) 0x8898500CL)
#endif

namespace
  {

  typedef HRESULT (WINAPI * fDWriteCreateFactory) (DWRITE_FACTORY_TYPE, REFIID, IUnknown **);
  typedef int (WINAPI * fGetUserDefaultLocaleName) (LPWSTR, int);

  bool bTriedInit = false;
  IDWriteFactory            * pFactory    = NULL;
  IDWriteFactory2           * pFactory2   = NULL;    // colour glyphs (Windows 8.1+)
  IDWriteGdiInterop         * pGdiInterop = NULL;
  IDWriteBitmapRenderTarget * pTarget     = NULL;
  IDWriteRenderingParams    * pParams     = NULL;
  UINT32 iTargetWidth  = 0;
  UINT32 iTargetHeight = 0;
  WCHAR sLocale [LOCALE_NAME_MAX_LENGTH] = L"";

  // text formats, one per output font
  struct FormatCacheEntry
    {
    LOGFONTW lf;
    FLOAT fEmSize;
    bool bEmoji;
    IDWriteTextFormat * pFormat;
    };

  const int FORMAT_CACHE_SIZE = 32;
  FormatCacheEntry FormatCache [FORMAT_CACHE_SIZE];
  int iFormatCacheCount = 0;
  int iFormatCacheNext = 0;

  // Renders DirectWrite glyph runs into the bitmap render target,
  // splitting colour glyphs (emoji) into their coloured layers.
  class CBitmapTextRenderer : public IDWriteTextRenderer
    {
    public:
      COLORREF m_colour;

      CBitmapTextRenderer (COLORREF colour) : m_colour (colour) { }

      // IUnknown (lives on the stack, so no reference counting)
      STDMETHOD (QueryInterface) (REFIID riid, void ** ppv)
        {
        if (riid == __uuidof (IUnknown) ||
            riid == __uuidof (IDWritePixelSnapping) ||
            riid == __uuidof (IDWriteTextRenderer))
          {
          *ppv = this;
          return S_OK;
          }
        *ppv = NULL;
        return E_NOINTERFACE;
        }
      STDMETHOD_ (ULONG, AddRef) () { return 1; }
      STDMETHOD_ (ULONG, Release) () { return 1; }

      // IDWritePixelSnapping
      STDMETHOD (IsPixelSnappingDisabled) (void *, BOOL * isDisabled)
        {
        *isDisabled = FALSE;
        return S_OK;
        }
      STDMETHOD (GetCurrentTransform) (void *, DWRITE_MATRIX * transform)
        {
        return pTarget->GetCurrentTransform (transform);
        }
      STDMETHOD (GetPixelsPerDip) (void *, FLOAT * pixelsPerDip)
        {
        *pixelsPerDip = pTarget->GetPixelsPerDip ();
        return S_OK;
        }

      // IDWriteTextRenderer
      STDMETHOD (DrawGlyphRun) (void *,
                                FLOAT x,
                                FLOAT y,
                                DWRITE_MEASURING_MODE mode,
                                DWRITE_GLYPH_RUN const * run,
                                DWRITE_GLYPH_RUN_DESCRIPTION const * description,
                                IUnknown *)
        {
        if (pFactory2)
          {
          IDWriteColorGlyphRunEnumerator * pLayers = NULL;
          HRESULT hr = pFactory2->TranslateColorGlyphRun (x, y, run, description,
                                                          mode, NULL, 0, &pLayers);
          if (SUCCEEDED (hr) && pLayers)
            {
            BOOL bMore = FALSE;
            while (SUCCEEDED (pLayers->MoveNext (&bMore)) && bMore)
              {
              DWRITE_COLOR_GLYPH_RUN const * pLayer = NULL;
              if (FAILED (pLayers->GetCurrentRun (&pLayer)) || !pLayer)
                break;
              COLORREF colour = m_colour;
              if (pLayer->paletteIndex != 0xFFFF)
                colour = RGB (ToByte (pLayer->runColor.r),
                              ToByte (pLayer->runColor.g),
                              ToByte (pLayer->runColor.b));
              pTarget->DrawGlyphRun (pLayer->baselineOriginX,
                                     pLayer->baselineOriginY,
                                     mode,
                                     &pLayer->glyphRun,
                                     pParams,
                                     colour,
                                     NULL);
              }
            pLayers->Release ();
            return S_OK;
            }
          }

        return pTarget->DrawGlyphRun (x, y, mode, run, pParams, m_colour, NULL);
        }

      STDMETHOD (DrawUnderline) (void *, FLOAT x, FLOAT y,
                                 DWRITE_UNDERLINE const * underline, IUnknown *)
        {
        FillLine (x, y + underline->offset, underline->width, underline->thickness);
        return S_OK;
        }

      STDMETHOD (DrawStrikethrough) (void *, FLOAT x, FLOAT y,
                                     DWRITE_STRIKETHROUGH const * strikethrough, IUnknown *)
        {
        FillLine (x, y + strikethrough->offset, strikethrough->width, strikethrough->thickness);
        return S_OK;
        }

      STDMETHOD (DrawInlineObject) (void *, FLOAT, FLOAT, IDWriteInlineObject *,
                                    BOOL, BOOL, IUnknown *)
        {
        return E_NOTIMPL;
        }

    private:
      static BYTE ToByte (const FLOAT f)
        {
        if (f <= 0.0f)
          return 0;
        if (f >= 1.0f)
          return 255;
        return (BYTE) (f * 255.0f + 0.5f);
        }

      void FillLine (const FLOAT x, const FLOAT y, const FLOAT width, const FLOAT thickness)
        {
        RECT r;
        r.left   = (LONG) (x + 0.5f);
        r.right  = (LONG) (x + width + 0.5f);
        r.top    = (LONG) (y + 0.5f);
        r.bottom = r.top + ((LONG) (thickness + 0.5f) > 1 ? (LONG) (thickness + 0.5f) : 1);
        HDC hMem = pTarget->GetMemoryDC ();
        COLORREF old = SetBkColor (hMem, m_colour);
        ExtTextOutW (hMem, 0, 0, ETO_OPAQUE, &r, NULL, 0, NULL);
        SetBkColor (hMem, old);
        }
    };  // end of class CBitmapTextRenderer

  bool InitDirectWrite (HDC hdc)
    {
    if (bTriedInit)
      return pTarget != NULL;
    bTriedInit = true;

    // load dwrite.dll from the system directory only
    WCHAR sPath [MAX_PATH];
    UINT iLen = GetSystemDirectoryW (sPath, MAX_PATH);
    if (iLen == 0 || iLen + 12 >= MAX_PATH)
      return false;
    wcscat_s (sPath, MAX_PATH, L"\\dwrite.dll");

    HMODULE hDWrite = LoadLibraryW (sPath);
    if (!hDWrite)
      return false;

    fDWriteCreateFactory pCreateFactory =
        (fDWriteCreateFactory) GetProcAddress (hDWrite, "DWriteCreateFactory");
    if (!pCreateFactory)
      return false;

    if (FAILED (pCreateFactory (DWRITE_FACTORY_TYPE_SHARED,
                                __uuidof (IDWriteFactory),
                                reinterpret_cast <IUnknown **> (&pFactory))))
      {
      pFactory = NULL;
      return false;
      }

    if (FAILED (pFactory->QueryInterface (__uuidof (IDWriteFactory2),
                                          reinterpret_cast <void **> (&pFactory2))))
      pFactory2 = NULL;

    if (FAILED (pFactory->GetGdiInterop (&pGdiInterop)))
      {
      pGdiInterop = NULL;
      return false;
      }

    if (FAILED (pFactory->CreateRenderingParams (&pParams)))
      {
      pParams = NULL;
      return false;
      }

    iTargetWidth = 64;
    iTargetHeight = 64;
    if (FAILED (pGdiInterop->CreateBitmapRenderTarget (hdc, iTargetWidth, iTargetHeight, &pTarget)))
      {
      pTarget = NULL;
      return false;
      }

    pTarget->SetPixelsPerDip (1.0f);   // we work in pixels

    // the user's locale picks between Chinese, Japanese and Korean forms of CJK characters
    // (looked up at run time because this project builds against the Windows XP headers)
    fGetUserDefaultLocaleName pGetLocaleName = (fGetUserDefaultLocaleName)
        GetProcAddress (GetModuleHandleW (L"kernel32.dll"), "GetUserDefaultLocaleName");
    if (!pGetLocaleName || pGetLocaleName (sLocale, LOCALE_NAME_MAX_LENGTH) == 0)
      wcscpy_s (sLocale, LOCALE_NAME_MAX_LENGTH, L"en-us");

    return true;
    }   // end of InitDirectWrite

  // the DirectWrite family name matching a GDI font, or its face name
  void FamilyNameFromLogFont (const LOGFONTW & lf, WCHAR * sFamily, const int iMax)
    {
    wcsncpy_s (sFamily, iMax, lf.lfFaceName, _TRUNCATE);

    IDWriteFont * pFont = NULL;
    if (FAILED (pGdiInterop->CreateFontFromLOGFONT (&lf, &pFont)) || !pFont)
      return;

    IDWriteFontFamily * pFamily = NULL;
    if (SUCCEEDED (pFont->GetFontFamily (&pFamily)) && pFamily)
      {
      IDWriteLocalizedStrings * pNames = NULL;
      if (SUCCEEDED (pFamily->GetFamilyNames (&pNames)) && pNames)
        {
        UINT32 iIndex = 0;
        BOOL bExists = FALSE;
        if (FAILED (pNames->FindLocaleName (L"en-us", &iIndex, &bExists)) || !bExists)
          iIndex = 0;
        UINT32 iNameLen = 0;
        if (SUCCEEDED (pNames->GetStringLength (iIndex, &iNameLen)) && (int) iNameLen < iMax)
          pNames->GetString (iIndex, sFamily, iMax);
        pNames->Release ();
        }
      pFamily->Release ();
      }
    pFont->Release ();
    }   // end of FamilyNameFromLogFont

  // bEmoji: start with the colour emoji font rather than the output font
  IDWriteTextFormat * GetTextFormat (const LOGFONTW & lf, const FLOAT fEmSize, const bool bEmoji)
    {
    for (int i = 0; i < iFormatCacheCount; i++)
      if (FormatCache [i].fEmSize == fEmSize &&
          FormatCache [i].bEmoji == bEmoji &&
          memcmp (&FormatCache [i].lf, &lf, sizeof lf) == 0)
        return FormatCache [i].pFormat;

    WCHAR sFamily [LF_FACESIZE + 64];
    if (bEmoji)
      wcscpy_s (sFamily, LF_FACESIZE + 64, L"Segoe UI Emoji");
    else
      FamilyNameFromLogFont (lf, sFamily, LF_FACESIZE + 64);

    IDWriteTextFormat * pFormat = NULL;
    if (FAILED (pFactory->CreateTextFormat (
                    sFamily,
                    NULL,     // system fonts
                    (DWRITE_FONT_WEIGHT) (lf.lfWeight > 0 ? lf.lfWeight : FW_NORMAL),
                    lf.lfItalic ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL,
                    DWRITE_FONT_STRETCH_NORMAL,
                    fEmSize,
                    sLocale,
                    &pFormat)) || !pFormat)
      return NULL;

    pFormat->SetWordWrapping (DWRITE_WORD_WRAPPING_NO_WRAP);

    // replace the oldest entry if the cache is full
    FormatCacheEntry & entry = FormatCache [iFormatCacheNext];
    if (iFormatCacheCount < FORMAT_CACHE_SIZE)
      iFormatCacheCount++;
    else if (entry.pFormat)
      entry.pFormat->Release ();
    entry.lf = lf;
    entry.fEmSize = fEmSize;
    entry.bEmoji = bEmoji;
    entry.pFormat = pFormat;
    iFormatCacheNext = (iFormatCacheNext + 1) % FORMAT_CACHE_SIZE;

    return pFormat;
    }   // end of GetTextFormat

  inline bool IsInvisibleJoiner (const WCHAR c)
    {
    return (c >= 0xFE00 && c <= 0xFE0F) ||  // variation selectors
           (c >= 0x200B && c <= 0x200F) ||  // zero width space, joiners, marks
           (c >= 0x2060 && c <= 0x206F);    // word joiner and invisible operators
    }

  // Is this cluster an emoji? Some emoji (such as U+2B50 star) are also in
  // black-and-white symbol fonts, which Windows would otherwise pick first.
  bool IsEmojiCluster (const WCHAR * s, const int n)
    {
    for (int i = 0; i < n; i++)
      {
      const WCHAR c = s [i];
      if (c == 0xFE0F)    // emoji presentation requested
        return true;
      if (c >= 0xD800 && c <= 0xDBFF && i + 1 < n)
        {
        unsigned long cp = 0x10000 + ((c - 0xD800) << 10) + (s [i + 1] - 0xDC00);
        if (cp >= 0x1F000 && cp <= 0x1FAFF)
          return true;
        }
      if (c >= 0x2000 && c <= 0x2BFF && UnicodeCharWidth (c) == 2)
        return true;
      }
    return false;
    }   // end of IsEmojiCluster

  }   // end of anonymous namespace


// Does this cluster (one character plus its zero-width characters, in UTF-16)
// need drawing by DirectWrite rather than with the currently selected GDI font?
bool UnicodeFallbackNeeded (HDC hdc, const WCHAR * s, const int n)
  {
  WCHAR sCheck [64];
  WORD  iGlyphs [64];
  int   iCheck = 0;

  for (int i = 0; i < n; i++)
    {
    const WCHAR c = s [i];

    // beyond U+FFFF (most emoji): GDI cannot draw these from the output font
    if (c >= 0xD800 && c <= 0xDFFF)
      return true;

    // emoji presentation requested
    if (c == 0xFE0F)
      return true;

    if (IsInvisibleJoiner (c))
      continue;

    // emoji in the BMP (they are the double-width characters in this range)
    if (c >= 0x2000 && c <= 0x2BFF && UnicodeCharWidth (c) == 2)
      return true;

    if (iCheck < 64)
      sCheck [iCheck++] = c;
    }

  if (iCheck == 0)
    return false;

  // raster fonts (such as Fixedsys) only have their own small character set
  TEXTMETRICW tm;
  if (!GetTextMetricsW (hdc, &tm))
    return false;
  if (!(tm.tmPitchAndFamily & (TMPF_TRUETYPE | TMPF_VECTOR)))
    {
    for (int i = 0; i < iCheck; i++)
      if (sCheck [i] >= 0x100)
        return true;
    return false;
    }

  // is every character in the font itself?
  if (GetGlyphIndicesW (hdc, sCheck, iCheck, iGlyphs, GGI_MARK_NONEXISTING_GLYPHS) == GDI_ERROR)
    return false;

  for (int i = 0; i < iCheck; i++)
    if (iGlyphs [i] == 0xFFFF)
      return true;

  return false;
  }   // end of UnicodeFallbackNeeded


// Draw one cluster with DirectWrite into the cells starting at (x, y),
// iCellsWidth pixels wide and iLineHeight pixels high, using the font and
// text colour selected into hdc. Returns false if it could not, in which case
// the caller should draw it with GDI.
bool DrawUnicodeFallback (HDC hdc,
                          const int x, const int y,
                          const int iCellsWidth, const int iLineHeight,
                          const WCHAR * s, const int n)
  {
  if (iCellsWidth <= 0 || iLineHeight <= 0 || n <= 0)
    return false;

  // only for drawing on screen (or into a bitmap for it), not printing
  if (GetDeviceCaps (hdc, TECHNOLOGY) != DT_RASDISPLAY || GetMapMode (hdc) != MM_TEXT)
    return false;

  if (!InitDirectWrite (hdc))
    return false;

  LOGFONTW lf;
  HGDIOBJ hFont = GetCurrentObject (hdc, OBJ_FONT);
  if (!hFont || GetObjectW (hFont, sizeof lf, &lf) == 0)
    return false;

  TEXTMETRICW tm;
  if (!GetTextMetricsW (hdc, &tm))
    return false;

  FLOAT fEmSize = (FLOAT) (tm.tmHeight - tm.tmInternalLeading);
  if (fEmSize <= 0.0f)
    fEmSize = (FLOAT) tm.tmHeight;
  if (fEmSize <= 0.0f)
    return false;

  IDWriteTextFormat * pFormat = GetTextFormat (lf, fEmSize, IsEmojiCluster (s, n));
  if (!pFormat)
    return false;

  IDWriteTextLayout * pLayout = NULL;
  if (FAILED (pFactory->CreateTextLayout (s, n, pFormat, 100000.0f, 100000.0f, &pLayout)) || !pLayout)
    return false;

  DWRITE_TEXT_RANGE range = { 0, (UINT32) n };
  if (lf.lfUnderline)
    pLayout->SetUnderline (TRUE, range);
  if (lf.lfStrikeOut)
    pLayout->SetStrikethrough (TRUE, range);

  DWRITE_TEXT_METRICS metrics;
  if (FAILED (pLayout->GetMetrics (&metrics)))
    {
    pLayout->Release ();
    return false;
    }

  // a glyph wider than its cells (some emoji, wide symbols) is shrunk to fit
  FLOAT fWidth = metrics.widthIncludingTrailingWhitespace;
  if (fWidth > (FLOAT) iCellsWidth)
    {
    pLayout->SetFontSize (fEmSize * (FLOAT) iCellsWidth / fWidth, range);
    if (SUCCEEDED (pLayout->GetMetrics (&metrics)))
      fWidth = metrics.widthIncludingTrailingWhitespace;
    }

  DWRITE_LINE_METRICS line;
  UINT32 iLines = 0;
  if (FAILED (pLayout->GetLineMetrics (&line, 1, &iLines)) || iLines < 1)
    {
    pLayout->Release ();
    return false;
    }

  // make sure the work bitmap is big enough
  if ((UINT32) iCellsWidth > iTargetWidth || (UINT32) iLineHeight > iTargetHeight)
    {
    UINT32 iNewWidth  = (UINT32) iCellsWidth > iTargetWidth ? (UINT32) iCellsWidth : iTargetWidth;
    UINT32 iNewHeight = (UINT32) iLineHeight > iTargetHeight ? (UINT32) iLineHeight : iTargetHeight;
    if (FAILED (pTarget->Resize (iNewWidth, iNewHeight)))
      {
      pLayout->Release ();
      return false;
      }
    iTargetWidth  = iNewWidth;
    iTargetHeight = iNewHeight;
    }

  // copy what is already there (background colour or image), draw on it, copy it back
  HDC hMem = pTarget->GetMemoryDC ();
  BitBlt (hMem, 0, 0, iCellsWidth, iLineHeight, hdc, x, y, SRCCOPY);

  // centre in the cells, with the baseline where GDI puts it
  FLOAT fOriginX = ((FLOAT) iCellsWidth - fWidth) / 2.0f;
  FLOAT fOriginY = (FLOAT) tm.tmAscent - line.baseline;

  CBitmapTextRenderer renderer (GetTextColor (hdc));
  HRESULT hr = pLayout->Draw (NULL, &renderer, fOriginX, fOriginY);
  pLayout->Release ();

  if (FAILED (hr))
    return false;   // nothing copied back, so GDI can still draw it

  BitBlt (hdc, x, y, iCellsWidth, iLineHeight, hMem, 0, 0, SRCCOPY);
  return true;
  }   // end of DrawUnicodeFallback
