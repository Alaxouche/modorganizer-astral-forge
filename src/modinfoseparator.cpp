#include "modinfoseparator.h"

#include <algorithm>

bool ModInfoSeparator::setName(const QString& name)
{
  return ModInfoRegular::setName(name);
}

std::vector<ModInfo::EFlag> ModInfoSeparator::getFlags() const
{
  {
    auto result = ModInfoRegular::getFlags();
    result.push_back(FLAG_SEPARATOR);
    return result;
  }
}

int ModInfoSeparator::getHighlight() const
{
  return HIGHLIGHT_CENTER;
}

QString ModInfoSeparator::getDescription() const
{
  return tr("This is a Separator");
}

QString ModInfoSeparator::name() const
{
  return ModInfoRegular::name();
}

int ModInfoSeparator::separatorLevel() const
{
  return std::clamp(m_SeparatorLevel.value_or(0), 0, MaxLevel);
}

void ModInfoSeparator::setSeparatorLevel(int level)
{
  level = std::clamp(level, 0, MaxLevel);
  if (level != separatorLevel()) {
    m_SeparatorLevel = level;
    saveChangedMeta();
  }
}

ModInfoSeparator::ModInfoSeparator(const QDir& path, OrganizerCore& core)
    : ModInfoRegular(path, core)
{}
