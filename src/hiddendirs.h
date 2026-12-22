#ifndef MODORGANIZER_HIDDENDIRS_INCLUDED
#define MODORGANIZER_HIDDENDIRS_INCLUDED

#include "modinfo.h"
#include "shared/directoryentry.h"
#include "shared/fileentry.h"

#include <string>
#include <unordered_map>
#include <vector>

// Whether files of the directory structure are hidden: by their own name or by the one
// of a folder above them. What is found for a folder is kept, so the parents are gone
// through once per folder and not once per file.
class HiddenDirs
{
public:
  bool isHidden(MOShared::FileEntry& file)
  {
    return isHiddenName(file.getName()) || isHidden(file.getParent());
  }

  bool isHidden(const MOShared::DirectoryEntry* dir)
  {
    m_Unknown.clear();
    bool hidden = false;
    for (; dir != nullptr; dir = dir->getParent()) {
      const auto known = m_Known.find(dir);
      if (known != m_Known.end()) {
        hidden = known->second;
        break;
      }
      m_Unknown.push_back(dir);
      if (isHiddenName(dir->getName())) {
        hidden = true;
        break;
      }
    }
    for (const auto* d : m_Unknown) {
      m_Known.emplace(d, hidden);
    }
    return hidden;
  }

private:
  const std::wstring m_Ext = ModInfo::s_HiddenExt.toStdWString();
  std::unordered_map<const MOShared::DirectoryEntry*, bool> m_Known;
  std::vector<const MOShared::DirectoryEntry*> m_Unknown;

  // from ModOrganizer2/modorganizer#2417: the wide string is compared (ASCII,
  // case-insensitive) instead of making a QString of every name
  bool isHiddenName(const std::wstring& s) const
  {
    if (s.size() < m_Ext.size()) {
      return false;
    }
    const auto lower = [](wchar_t c) {
      return c >= L'A' && c <= L'Z' ? static_cast<wchar_t>(c + (L'a' - L'A')) : c;
    };
    const auto offset = s.size() - m_Ext.size();
    for (std::size_t i = 0; i < m_Ext.size(); ++i) {
      if (lower(s[offset + i]) != lower(m_Ext[i])) {
        return false;
      }
    }
    return true;
  }
};

#endif  // MODORGANIZER_HIDDENDIRS_INCLUDED
