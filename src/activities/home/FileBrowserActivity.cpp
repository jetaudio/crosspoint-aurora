#include "FileBrowserActivity.h"

#include <Epub.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Memory.h>
#include <Utf8.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <functional>

#include "ClippingStore.h"
#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "MappedInputManager.h"
#include "RecentBooksStore.h"
#include "activities/util/ConfirmationActivity.h"
#include "activities/util/HomeTabBar.h"
#include "activities/util/KeyboardEntryActivity.h"
#include "components/UITheme.h"
#include "components/UiAppHelpers.h"
#include "fontIds.h"
#include "util/BookCacheUtils.h"
#include "util/BookmarkUtil.h"

namespace fui = freeink::ui;

namespace {
constexpr unsigned long GO_HOME_MS = 1000;
constexpr size_t NAME_BUFFER_SIZE = 500;

std::string getBookCachePath(const std::string& path) {
  const char* prefix = nullptr;
  if (FsHelpers::hasReflowableBookExtension(path)) {
    return Epub::findCachePath(path, "/.crosspoint");
  } else if (FsHelpers::hasXtcExtension(path)) {
    prefix = "xtc_";
  } else {
    return "";
  }
  return std::string("/.crosspoint/") + prefix + std::to_string(std::hash<std::string>{}(path));
}

bool moveStatePath(const std::string& oldPath, const std::string& newPath, bool& moved) {
  moved = false;
  if (oldPath.empty() || !Storage.exists(oldPath.c_str())) return true;
  if (Storage.exists(newPath.c_str())) {
    LOG_ERR("FileBrowser", "Rename state target already exists: %s", newPath.c_str());
    return false;
  }
  moved = Storage.rename(oldPath.c_str(), newPath.c_str());
  if (!moved) LOG_ERR("FileBrowser", "Failed to move rename state: %s -> %s", oldPath.c_str(), newPath.c_str());
  return moved;
}

void rollBackStatePath(const std::string& oldPath, const std::string& newPath, const bool moved) {
  if (moved && !Storage.rename(newPath.c_str(), oldPath.c_str())) {
    LOG_ERR("FileBrowser", "Failed to roll back rename state: %s -> %s", newPath.c_str(), oldPath.c_str());
  }
}
}  // namespace

std::string getFileExtension(const std::string& filename);

void formatFileName(const std::string& filename, char* buffer, const size_t bufferSize) {
  if (filename.empty()) {
    buffer[0] = '\0';
    return;
  }
  const bool isDirectory = filename.back() == '/';
  const size_t dot = isDirectory ? filename.size() - 1 : filename.rfind('.');
  const int length = static_cast<int>(dot == std::string::npos ? filename.size() : dot);
  snprintf(buffer, bufferSize, "%.*s", length, filename.c_str());
  // Compose only the display copy; filesystem lookup needs the raw entry bytes.
  utf8ComposeNfcInPlace(buffer);
}

FileBrowserActivity::FileBrowserActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                                         std::string initialPath, const Mode mode)
    : UiListActivity("FileBrowser", renderer, mappedInput, /*wantsTouchLongPress=*/true),
      mode(mode),
      basepath(initialPath.empty() ? "/" : std::move(initialPath)) {}

void FileBrowserActivity::loadFiles() {
  files.clear();
  for (SizeEntry& cached : sizeCache) cached = SizeEntry{};

  auto root = Storage.open(basepath.c_str());
  if (!root || !root.isDirectory()) {
    return;
  }

  root.rewindDirectory();

  if (!fileNameBuffer) {
    LOG_ERR("FileBrowser", "fileNameBuffer not allocated");
    root.close();
    return;
  }

  // Size `files` once before the fill loop: doubling growth on a large folder
  // holds the old and new string blocks live across the final realloc. The
  // count-only pass reads no names, so filtered-out entries just over-reserve
  // by a few slots.
  size_t entryCount = 0;
  for (auto file = root.openNextFile(); file; file = root.openNextFile()) ++entryCount;
  root.rewindDirectory();
  files.reserve(entryCount);

  for (auto file = root.openNextFile(); file; file = root.openNextFile()) {
    file.getName(fileNameBuffer.get(), NAME_BUFFER_SIZE);
    const bool isDirectory = file.isDirectory();
    if ((!SETTINGS.showHiddenFiles && fileNameBuffer[0] == '.') ||
        strcmp(fileNameBuffer.get(), "System Volume Information") == 0) {
      continue;
    }

    if (isDirectory) {
      files.emplace_back(std::string(fileNameBuffer.get()) + "/");
    } else {
      std::string_view filename{fileNameBuffer.get()};
      if (mode == Mode::PickFirmware) {
        // Firmware picker: only show .bin files.
        if (FsHelpers::checkFileExtension(filename, ".bin")) {
          files.emplace_back(filename);
        }
      } else if (FsHelpers::hasReflowableBookExtension(filename) || FsHelpers::hasXtcExtension(filename) ||
                 FsHelpers::hasImageExtension(filename)) {
        files.emplace_back(filename);
      }
    }
  }
  root.close();
  FsHelpers::sortFileList(files);
}

// fui::ListProps::rowProvider — formats row `index` from files[index] into the
// activity's scratch buffers on demand. Runs on the render task only for the
// rows the list actually lays out, so nothing per-file is materialized beyond
// `files` itself. The label/value pointers stay valid until the next call,
// which is all the provider contract requires. The "[folder]" format is
// theme-dependent, but it's re-derived here on every
// repaint, so a theme change picked up while this activity was paused
// underneath another screen needs no cache invalidation.
void FileBrowserActivity::provideRow(void* ctx, const uint16_t index, fui::ListItem& item) {
  auto* self = static_cast<FileBrowserActivity*>(ctx);
  if (index >= self->files.size()) return;
  const std::string& entry = self->files[index];
  const bool isDirectory = !entry.empty() && entry.back() == '/';
  formatFileName(entry, self->rowNameBuf, sizeof(self->rowNameBuf));
  // A name that is only an extension (".epub") would leave the row blank.
  if (self->rowNameBuf[strspn(self->rowNameBuf, " ")] == '\0') {
    snprintf(self->rowNameBuf, sizeof(self->rowNameBuf), "%s", entry.c_str());
  }
  item.label = self->rowNameBuf;

  // Second line: what the entry is. A folder says so and carries the "›" that
  // marks every row leading somewhere; a file gives its kind and size, which is
  // what tells two editions of one title apart.
  if (isDirectory) {
    snprintf(self->rowDetailBuf, sizeof(self->rowDetailBuf), "%s", tr(STR_FOLDER));
    item.value = "›";
  } else {
    char kind[12] = "";
    if (SETTINGS.showFileExtensions) {
      if (const char* extension = strrchr(entry.c_str(), '.')) {
        size_t n = 0;
        for (const char* p = extension + 1; *p && n + 1 < sizeof(kind); ++p) {
          kind[n++] = (*p >= 'a' && *p <= 'z') ? static_cast<char>(*p - 'a' + 'A') : *p;
        }
        kind[n] = '\0';
      }
    }
    const uint32_t bytes = self->fileSizeFor(index);
    char size[16];
    if (bytes >= 1024u * 1024u) {
      const uint32_t tenths =
          static_cast<uint32_t>((static_cast<uint64_t>(bytes) * 10 + 512u * 1024u) / (1024u * 1024u));
      snprintf(size, sizeof(size), "%u.%u MB", static_cast<unsigned>(tenths / 10), static_cast<unsigned>(tenths % 10));
    } else {
      snprintf(size, sizeof(size), "%u KB", static_cast<unsigned>((bytes + 1023u) / 1024u));
    }
    snprintf(self->rowDetailBuf, sizeof(self->rowDetailBuf), kind[0] ? "%s · %s" : "%s%s", kind, size);
  }
  item.subtitle = self->rowDetailBuf;
  item.icon = listIconFor(UITheme::getFileIcon(entry), 32);
  item.actionValue = static_cast<int16_t>(index);
}

uint32_t FileBrowserActivity::fileSizeFor(const uint16_t index) {
  for (const SizeEntry& cached : sizeCache) {
    if (cached.index == index) return cached.bytes;
  }
  std::string path = basepath;
  if (path.empty() || path.back() != '/') path += '/';
  path += files[index];
  uint32_t bytes = 0;
  HalFile file = Storage.open(path.c_str());
  if (file) {
    bytes = static_cast<uint32_t>(file.fileSize());
    file.close();
  }
  sizeCache[sizeCacheNext] = SizeEntry{index, bytes};
  sizeCacheNext = static_cast<uint8_t>((sizeCacheNext + 1) % SIZE_CACHE_ROWS);
  return bytes;
}

// Where this folder sits, as a trail from the card's root. When it does not fit,
// leading folders give way to an ellipsis: the end of the trail is the part
// that says where you are.
std::string FileBrowserActivity::breadcrumb(const int fontId, const int maxWidth) const {
  static constexpr char SEPARATOR[] = "  ›  ";
  static constexpr char ELLIPSIS[] = "\xe2\x80\xa6";
  std::vector<std::string> parts;
  size_t start = 0;
  while (start < basepath.size()) {
    const size_t slash = basepath.find('/', start);
    const size_t end = slash == std::string::npos ? basepath.size() : slash;
    if (end > start) parts.push_back(basepath.substr(start, end - start));
    if (slash == std::string::npos) break;
    start = slash + 1;
  }
  const auto join = [&](const size_t first, const bool elided) {
    std::string out = elided ? std::string(ELLIPSIS) : std::string(tr(STR_SD_CARD));
    for (size_t i = first; i < parts.size(); ++i) {
      out += SEPARATOR;
      out += parts[i];
    }
    return out;
  };
  std::string trail = join(0, false);
  for (size_t first = 1; first < parts.size() && renderer.getTextWidth(fontId, trail.c_str()) > maxWidth; ++first) {
    trail = join(first, true);
  }
  return trail;
}

void FileBrowserActivity::onEnter() {
  UiListActivity::onEnter();

  fileNameBuffer = makeUniqueNoThrow<char[]>(NAME_BUFFER_SIZE);
  if (!fileNameBuffer) {
    LOG_ERR("FileBrowser", "malloc failed for name buffer");
    return;
  }

  // If Confirm was held while this activity opened (typical when launched from a menu), ignore
  // its release — otherwise we'd immediately auto-open whatever is at index 0.
  lockNextConfirmRelease = mappedInput.isPressed(MappedInputManager::Button::Confirm);

  auto root = Storage.open(basepath.c_str());
  if (!root) {
    basepath = "/";
    loadFiles();
  } else if (!root.isDirectory()) {
    // Opened straight onto a file (e.g. resume): a Back still held from the previous screen
    // must not read as this screen's long-press jump to root.
    lockLongPressBack = mappedInput.isPressed(MappedInputManager::Button::Back);

    const std::string oldPath = basepath;
    basepath = FsHelpers::extractFolderPath(basepath);
    loadFiles();

    const auto pos = oldPath.find_last_of('/');
    const std::string fileName = oldPath.substr(pos + 1);
    // The first screen build pulls the viewport to it (ListNav follow-on-build).
    nav.selected = static_cast<int>(findEntry(fileName));
  } else {
    loadFiles();
  }
}

void FileBrowserActivity::onExit() {
  Activity::onExit();
  files.clear();
  fileNameBuffer.reset();
}

// To avoid traversing directories twice (once for cache clearing, once for deletion),
// we do both in one pass here, instead of using Storage.removeDir
bool FileBrowserActivity::removeDirFile(const std::string& fullPath) {
  auto file = Storage.open(fullPath.c_str());
  if (!file) {
    LOG_ERR("FileBrowser", "Failed to open for metadata clearing: %s", fullPath.c_str());
    return false;
  }

  if (!file.isDirectory()) {
    file.close();
    return removeBookFile(fullPath);
  }
  file.close();

  if (!fileNameBuffer) {
    LOG_ERR("FileBrowser", "fileNameBuffer not allocated");
    return false;
  }

  // Stack of (dirPath, postOrder): postOrder=true means rmdir this path after children are processed.
  std::vector<std::pair<std::string, bool>> stack;
  stack.reserve(16);
  stack.push_back({fullPath, false});

  while (!stack.empty()) {
    auto [currentPath, postOrder] = std::move(stack.back());
    stack.pop_back();

    if (postOrder) {
      if (!Storage.rmdir(currentPath.c_str())) {
        LOG_ERR("FileBrowser", "Failed to rmdir: %s", currentPath.c_str());
        return false;
      }
      continue;
    }

    auto dir = Storage.open(currentPath.c_str());
    if (!dir) {
      LOG_ERR("FileBrowser", "Failed to open dir: %s", currentPath.c_str());
      return false;
    }
    if (!dir.isDirectory()) {
      LOG_ERR("FileBrowser", "Not a directory: %s", currentPath.c_str());
      return false;
    }

    // Push this dir for post-order rmdir (after all children are processed).
    stack.push_back({currentPath, true});

    dir.rewindDirectory();
    for (auto entry = dir.openNextFile(); entry; entry = dir.openNextFile()) {
      entry.getName(fileNameBuffer.get(), NAME_BUFFER_SIZE);
      if (strcmp(fileNameBuffer.get(), ".") == 0 || strcmp(fileNameBuffer.get(), "..") == 0) {
        continue;
      }
      std::string entryPath = currentPath;
      if (entryPath.back() != '/') {
        entryPath += "/";
      }
      entryPath += fileNameBuffer.get();

      const bool isDir = entry.isDirectory();
      entry.close();

      if (isDir) {
        stack.push_back({std::move(entryPath), false});
      } else {
        if (!removeBookFile(entryPath)) {
          LOG_ERR("FileBrowser", "Failed to remove file: %s", entryPath.c_str());
          return false;
        }
      }
    }
  }

  return true;
}

void FileBrowserActivity::activateIndex(const int index) {
  (void)index;  // base already synced nav.selected to the tapped row
  // Activation navigates or opens; a lingering flash would gray an unrelated
  // row on the next list.
  app.clearTapFlash();
  activateSelected();
}

void FileBrowserActivity::onRowLongPress(const int index) {
  (void)index;  // base already synced nav.selected to the pressed row
  app.clearTapFlash();
  if (mode == Mode::Books) {
    showEntryActions();
  } else {
    activateSelected();
  }
}

#if FREEINK_CAP_TOUCH
void FileBrowserActivity::swipeDelete(const int index) {
  nav.selected = index;
  deleteSelected();
}
#endif

void FileBrowserActivity::activateSelected() {
  if (files.empty()) return;
  // A touch activation can carry a row index captured before a delete/reload
  // shrank the list; the next render re-registers the rows.
  if (nav.selected < 0 || nav.selected >= listCount()) return;

  const std::string& entry = files[nav.selected];
  bool isDirectory = (entry.back() == '/');

  // Firmware picker: select file -> return path; navigate into directories normally.
  if (mode == Mode::PickFirmware && !isDirectory) {
    std::string cleanBasePath = basepath;
    if (cleanBasePath.back() != '/') cleanBasePath += "/";
    ActivityResult res{FilePathResult{cleanBasePath + entry}};
    res.isCancelled = false;
    setResult(std::move(res));
    finish();
    return;
  }

  // buildScreen() runs on the render task and reads basepath plus `files`
  // through the row provider; mutate only under the render lock.
  RenderLock lock(*this);
  // A file open can fail and leave this screen up, so only a directory change edits basepath.
  std::string dir = basepath;
  if (dir.back() != '/') dir += "/";

  if (isDirectory) {
    basepath = dir + entry.substr(0, entry.length() - 1);
    loadFiles();
    nav.selected = 0;
    nav.top = 0;
    lock.unlock();
    requestUpdate();
  } else {
    const std::string fullPath = dir + entry;
    lock.unlock();  // onSelectBook launches an activity; don't hold the lock across it
    onSelectBook(fullPath);
  }
}

namespace {
// "EPUB · 1.4 MB": what the entry is, for the line under its name on the action sheet.
std::string fileDetailLine(const std::string& entry, const std::string& fullPath) {
  std::string detail;
  const auto dot = entry.rfind('.');
  if (dot != std::string::npos && dot + 1 < entry.size()) {
    detail = entry.substr(dot + 1);
    std::transform(detail.begin(), detail.end(), detail.begin(),
                   [](const unsigned char c) { return static_cast<char>(std::toupper(c)); });
  }

  HalFile file;
  if (!Storage.openFileForRead("FileBrowser", fullPath, file)) return detail;
  const uint64_t bytes = file.fileSize64();
  file.close();

  char size[24];
  constexpr uint64_t KIB = 1024;
  constexpr uint64_t MIB = KIB * KIB;
  if (bytes >= MIB) {
    const uint64_t tenths = (bytes * 10 + MIB / 2) / MIB;
    snprintf(size, sizeof(size), "%u.%u MB", static_cast<unsigned>(tenths / 10), static_cast<unsigned>(tenths % 10));
  } else {
    snprintf(size, sizeof(size), "%u KB", static_cast<unsigned>((bytes + KIB - 1) / KIB));
  }
  if (!detail.empty()) detail += "  \xC2\xB7  ";  // middle dot
  return detail + size;
}
}  // namespace

// Action sheet for the entry under the cursor: its own name as the title, what it is
// beneath, then the actions in order of how often they are wanted, with the destructive
// one last so it is never the row next to Open.
void FileBrowserActivity::showEntryActions() {
  if (mode != Mode::Books || files.empty() || optionPopup.isActive() || nav.selected < 0 ||
      nav.selected >= listCount()) {
    return;
  }

  const std::string& entry = files[nav.selected];
  const bool isDirectory = entry.back() == '/';
  std::string cleanBasePath = basepath;
  if (cleanBasePath.back() != '/') cleanBasePath += "/";

  const std::string name = utf8ComposeNfc(isDirectory ? entry.substr(0, entry.size() - 1) : entry);
  const std::string detail = isDirectory ? std::string(tr(STR_FOLDER)) : fileDetailLine(entry, cleanBasePath + entry);

  // Folders cannot be renamed here (startRename() only moves a book and its state).
  const char* const fileActions[] = {tr(STR_OPEN), tr(STR_RENAME), tr(STR_DELETE)};
  const char* const directoryActions[] = {tr(STR_OPEN), tr(STR_DELETE)};
  const auto onSelect = [this, isDirectory](const int index) {
    if (index == 0) {
      activateSelected();
    } else if (!isDirectory && index == 1) {
      startRename();
    } else {
      deleteSelected();
    }
  };
  if (isDirectory) {
    optionPopup.show(name.c_str(), detail.c_str(), directoryActions, 2, 0, onSelect);
  } else {
    optionPopup.show(name.c_str(), detail.c_str(), fileActions, 3, 0, onSelect);
  }
  requestUpdate();
}

void FileBrowserActivity::deleteSelected() {
  if (files.empty() || nav.selected < 0 || nav.selected >= listCount()) return;

  std::string cleanBasePath = basepath;
  if (cleanBasePath.back() != '/') cleanBasePath += "/";
  const std::string entry = files[nav.selected];
  const std::string fullPath = cleanBasePath + entry;

  auto handler = [this, fullPath](const ActivityResult& res) {
    if (res.isCancelled) {
      LOG_DBG("FileBrowser", "Delete cancelled by user");
      return;
    }

    LOG_DBG("FileBrowser", "Attempting to delete: %s", fullPath.c_str());
    if (!removeDirFile(fullPath)) {
      LOG_ERR("FileBrowser", "Failed to delete: %s", fullPath.c_str());
      return;
    }

    LOG_DBG("FileBrowser", "Deleted successfully");
    {
      RenderLock lock(*this);
      loadFiles();
      if (files.empty()) {
        nav.selected = 0;
      } else if (nav.selected >= listCount()) {
        nav.selected = listCount() - 1;
      }
      nav.follow(listCount());
    }
    requestUpdate(true);
  };

  auto confirmation = makeUniqueNoThrow<ConfirmationActivity>(renderer, mappedInput, tr(STR_DELETE_ITEM_CONFIRM),
                                                              utf8ComposeNfc(entry));
  if (!confirmation) {
    LOG_ERR("FileBrowser", "OOM: delete confirmation");
    return;
  }
  startActivityForResult(std::move(confirmation), std::move(handler));
}

void FileBrowserActivity::startRename() {
  if (files.empty() || nav.selected < 0 || nav.selected >= listCount()) return;

  const std::string oldEntry = files[nav.selected];
  if (oldEntry.back() == '/') return;

  std::string cleanBasePath = basepath;
  if (cleanBasePath.back() != '/') cleanBasePath += "/";
  const std::string oldPath = cleanBasePath + oldEntry;
  const std::string extension = getFileExtension(oldEntry);
  const std::string initialStem = utf8ComposeNfc(oldEntry.substr(0, oldEntry.size() - extension.size()));
  const size_t maxStemLength = NAME_BUFFER_SIZE - extension.size() - 1;
  auto keyboard = makeUniqueNoThrow<KeyboardEntryActivity>(renderer, mappedInput, tr(STR_RENAME), initialStem,
                                                           maxStemLength, InputType::Text);
  if (!keyboard) {
    LOG_ERR("FileBrowser", "OOM: rename keyboard");
    return;
  }
  startActivityForResult(std::move(keyboard), [this, oldPath, oldEntry, extension](const ActivityResult& result) {
    if (result.isCancelled) return;
    renameSelectedFile(oldPath, oldEntry, std::get<KeyboardResult>(result.data).text, extension);
  });
}

void FileBrowserActivity::renameSelectedFile(const std::string& oldPath, const std::string& oldEntry,
                                             const std::string& newStem, const std::string& extension) {
  const std::string newEntry = newStem + extension;
  if (newStem.empty() || newEntry.size() >= NAME_BUFFER_SIZE || !FsHelpers::isSafePathComponent(newEntry)) {
    LOG_ERR("FileBrowser", "Invalid rename target: %s", newEntry.c_str());
    return;
  }
  if (newEntry == utf8ComposeNfc(oldEntry)) return;

  const std::string parentPath = FsHelpers::extractFolderPath(oldPath);
  const std::string newPath = (parentPath == "/" ? parentPath : parentPath + "/") + newEntry;
  if (Storage.exists(newPath.c_str())) {
    LOG_ERR("FileBrowser", "Rename target already exists: %s", newPath.c_str());
    return;
  }

  const std::string oldCachePath = getBookCachePath(oldPath);
  // Key only: an old path-only cache for newPath belongs to a different book.
  const std::string newCachePath = FsHelpers::hasReflowableBookExtension(newPath)
                                       ? Epub::makeCachePath(newPath, "/.crosspoint", oldPath)
                                       : getBookCachePath(newPath);
  const bool hasBookmarks = FsHelpers::hasReflowableBookExtension(oldPath);
  const std::string oldBookmarkPath = hasBookmarks ? BookmarkUtil::getBookmarkPath(oldPath) : "";
  const std::string newBookmarkPath = hasBookmarks ? BookmarkUtil::getBookmarkPath(newPath) : "";
  bool cacheMoved = false;
  bool bookmarksMoved = false;
  if (!moveStatePath(oldCachePath, newCachePath, cacheMoved)) return;
  if (!moveStatePath(oldBookmarkPath, newBookmarkPath, bookmarksMoved)) {
    rollBackStatePath(oldCachePath, newCachePath, cacheMoved);
    return;
  }
  if (!ClippingStore::moveBook(oldPath, newPath)) {
    LOG_ERR("FileBrowser", "Failed to rename file: %s -> %s", oldPath.c_str(), newPath.c_str());
    rollBackStatePath(oldBookmarkPath, newBookmarkPath, bookmarksMoved);
    rollBackStatePath(oldCachePath, newCachePath, cacheMoved);
    return;
  }

  sleepImageChanged(newPath.c_str());
  RECENT_BOOKS.updatePath(oldPath, newPath, oldCachePath, newCachePath);
  if (APP_STATE.openEpubPath == oldPath) {
    APP_STATE.openEpubPath = newPath;
    if (!APP_STATE.saveToFile()) LOG_ERR("FileBrowser", "Failed to save renamed open-book path");
  }

  {
    RenderLock lock(*this);
    loadFiles();
    nav.selected = static_cast<int>(findEntry(newEntry));
    nav.follow(listCount());
  }
  requestUpdate(true);
}

// Tab mode reserves the front Left/Right pair for the bottom bar, so only the side
// buttons walk the list there (the base uses the logical Nav pair, which folds
// front Left/Right in and would move the selection on a held tab press).
void FileBrowserActivity::navigateButtons() {
  if (!(mode == Mode::Books && GUI.ownsHomeLayout())) {
    UiListActivity::navigateButtons();
    return;
  }
  const int count = listCount();
  buttonNavigator.onPressAndContinuous({MappedInputManager::Button::Up}, [this, count] {
    moveSelectionTo(ButtonNavigator::previousIndex(activeNav().selected, count));
  });
  buttonNavigator.onPressAndContinuous({MappedInputManager::Button::Down}, [this, count] {
    moveSelectionTo(ButtonNavigator::nextIndex(activeNav().selected, count));
  });
}

bool FileBrowserActivity::handleCustomInput() {
  if (optionPopup.handleInput(mappedInput, [this] { requestUpdate(); })) return true;

  // Aurora "Browse" tab: front Left/Right walk the bottom bar (the side Up/Down pair
  // keeps the list). Not in the firmware picker, a pushed sub-activity with no tab bar.
  if (mode == Mode::Books && GUI.ownsHomeLayout() && HomeTabBar::handleLeftRight(mappedInput, HomeTabBar::Browse)) {
    return true;
  }
  if (mode == Mode::Books && GUI.ownsHomeLayout() && HomeTabBar::handleTap(mappedInput, renderer, HomeTabBar::Browse)) {
    return true;
  }

  // A Back carried in from the previous screen (see onEnter) owns its own release.
  if (lockLongPressBack && mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    lockLongPressBack = false;
    return true;
  }

  // Long press BACK (1s+) goes to root folder (Books mode only).
  // In firmware-pick mode we keep navigation simple: short Back = up dir / cancel.
  // A synthetic Back (home-key tap bound to Back) has no hold time of its own,
  // so it must never read as a long press here.
  if (mode == Mode::Books && mappedInput.wasReleased(MappedInputManager::Button::Back) &&
      !mappedInput.wasSyntheticBack() && mappedInput.getHeldTime() >= GO_HOME_MS && basepath != "/") {
    {
      // buildScreen() runs on the render task and reads basepath plus `files`
      // through the row provider; mutate only under the render lock.
      RenderLock lock(*this);
      basepath = "/";
      loadFiles();
      nav.selected = 0;
      nav.top = 0;
    }
    requestUpdate();
    return true;
  }

  return false;
}

bool FileBrowserActivity::handleButtons() {
  // A Confirm carried in from the previous screen (see onEnter) owns its own
  // release, long or short.
  if (lockNextConfirmRelease && mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    lockNextConfirmRelease = false;
    return true;
  }

  if (mode == Mode::Books && mappedInput.wasLongPressed(MappedInputManager::Button::Confirm, GO_HOME_MS)) {
    app.clearTapFlash();
    showEntryActions();
    return true;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    activateSelected();
    return true;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    // Short press: go up one directory, or go home if at root. A synthetic Back
    // (home-key tap bound to Back) counts as short — see wasSyntheticBack().
    if (mappedInput.wasSyntheticBack() || mappedInput.getHeldTime() < GO_HOME_MS) {
      if (basepath != "/") {
        const std::string oldPath = basepath;

        {
          // buildScreen() runs on the render task and reads basepath plus `files`
          // through the row provider; mutate only under the render lock.
          RenderLock lock(*this);
          basepath.replace(basepath.find_last_of('/'), std::string::npos, "");
          if (basepath.empty()) basepath = "/";
          loadFiles();

          const auto pos = oldPath.find_last_of('/');
          const std::string dirName = oldPath.substr(pos + 1) + "/";
          nav.selected = static_cast<int>(findEntry(dirName));
          nav.top = 0;
          nav.follow(listCount());
        }

        requestUpdate();
      } else if (mode == Mode::PickFirmware) {
        // Firmware picker at root: cancel back to caller instead of going home.
        ActivityResult res;
        res.isCancelled = true;
        setResult(std::move(res));
        finish();
      } else {
        onGoHome();
      }
    }
    return true;
  }

  return false;
}

void FileBrowserActivity::render(RenderLock&& lock) {
  if (optionPopup.processRender(renderer, mappedInput)) return;
  UiListActivity::render(std::move(lock));
}

std::string getFileExtension(const std::string& filename) {
  if (filename.back() == '/') {
    return "";
  }
  const auto pos = filename.rfind('.');
  return filename.substr(pos);
}

void FileBrowserActivity::buildScreen(UiScreen& screen) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  // Content below the GUI.drawHeader band, above the button hints — plus the Aurora
  // bottom bar in tab mode, and minus the hint row when the user hid it. The right
  // inset keeps the rows clear of the side Up/Down hints drawn along that edge.
  const bool tabMode = mode == Mode::Books && GUI.ownsHomeLayout();
  const int hintH = (tabMode && !SETTINGS.showFrontButtonHints()) ? 0 : metrics.buttonHintsHeight;
  const int bottom = hintH + (tabMode ? GUI.bottomBarHeight() : 0);
  const int rightInset = (tabMode && SETTINGS.showEdgeButtonHints()) ? (metrics.sideButtonHintsWidth + 10) : 0;
  screen.setContentMargin(fui::Insets{static_cast<int16_t>(metrics.topPadding + metrics.headerHeight),
                                      static_cast<int16_t>(rightInset), static_cast<int16_t>(bottom), 0});
  // Below the root, a one-line trail under the header says where this folder
  // sits; a hairline sets it apart from the rows. The root needs neither.
  if (basepath != "/") {
    const int lineHeight = renderer.getLineHeight(SMALL_FONT_ID);
    const fui::Rect band = screen.takeTop(static_cast<int16_t>(lineHeight + metrics.verticalSpacing));
    const std::string trail = breadcrumb(SMALL_FONT_ID, band.width - metrics.contentSidePadding * 2);
    renderer.drawText(SMALL_FONT_ID, band.x + metrics.contentSidePadding, band.y + (band.height - lineHeight) / 2,
                      trail.c_str());
    screen.target().fill(fui::Rect{band.x, static_cast<int16_t>(band.y + band.height - 1), band.width, 1},
                         fui::Paint::solid(fui::Color::Black));
  } else {
    screen.spacer(static_cast<int16_t>(metrics.verticalSpacing));
  }

  if (files.empty()) {
    screen.centeredText(mode == Mode::PickFirmware ? tr(STR_NO_BIN_FILES) : tr(STR_NO_FILES_FOUND),
                        screen.theme().bodyText);
    return;
  }

  fui::ListProps props = makeListProps();
  props.rowProvider = &FileBrowserActivity::provideRow;
  props.rowProviderCtx = this;
  props.count = static_cast<uint16_t>(files.size());
  props.action = ACTION_ROW;
  // Tap opens/navigates; long-press shows entry actions (physical buttons stay in loop()).
  props.inputMask = fui::InputTouch | fui::InputLongPress;
  props.valueInset = 8;  // air between the folder chevron and the row edge
  // Finger-sized rows: the name in the body face (two lines for long titles),
  // the detail line a size down beneath it, a 32 px icon in front.
  fui::TextStyle label = screen.theme().bodyText;
  label.maxLines = 2;
  props.labelText = label;
  props.subtitleText = screen.theme().smallText;
  props.valueText = screen.theme().bodyText;
  props.iconSize = 32;
  // The value slot only ever holds the chevron: let the name use the full width.
  props.balanceWrappedLabelWithValue = false;
  syncListViewport(screen, props);
  // Prewarm the window at the final viewport (syncListViewport just applied
  // follow/clamping to nav.top) before the list resolves rows through the
  // provider.
#if FREEINK_CAP_TOUCH
  if (mode == Mode::Books) configureSwipeDelete(screen, props);
#endif
  screen.list(props);
}

void FileBrowserActivity::drawChrome() {
  const auto pageWidth = renderer.getScreenWidth();
  const auto& metrics = UITheme::getInstance().getMetrics();

  // A subfolder's header names the folder Back goes up to ("‹ Parent"); the
  // root is the Files tab and keeps its plain title.
  std::string title;
  if (mode == Mode::PickFirmware) {
    title = backHeader(StrId::STR_ACTION_BACK);
  } else if (basepath == "/") {
    title = tr(STR_BROWSER);
  } else {
    const std::string parent = FsHelpers::extractFolderPath(basepath);
    title = backHeader(parent == "/" ? tr(STR_BROWSER) : parent.substr(parent.rfind('/') + 1).c_str());
  }
  // Header via GUI.drawHeader (already FreeInkUI-themed) for the battery
  // indicator; the rest of the screen renders through the app.
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight}, title.c_str());
}

void FileBrowserActivity::drawFooter() {
  const char* backLabel = (basepath == "/") ? (mode == Mode::PickFirmware ? tr(STR_BACK) : tr(STR_HOME)) : tr(STR_BACK);
  // In PickFirmware mode, Confirm on a .bin returns the path to the caller (not "open"); show
  // STR_SELECT instead. Directories in the same picker still descend, so keep STR_OPEN there.
  const bool selectingFirmwareFile = mode == Mode::PickFirmware && !files.empty() && nav.selected >= 0 &&
                                     nav.selected < listCount() && files[nav.selected].back() != '/';
  const char* confirmLabel = files.empty() ? "" : (selectingFirmwareFile ? tr(STR_SELECT) : tr(STR_OPEN));
  if (mode == Mode::Books && GUI.ownsHomeLayout()) {
    // Front Left/Right switch tabs; the side Up/Down pair moves the list selection.
    const auto tabLabels = mappedInput.mapLabels(backLabel, confirmLabel, tr(STR_DIR_LEFT), tr(STR_DIR_RIGHT));
    GUI.drawButtonHints(renderer, tabLabels.btn1, tabLabels.btn2, tabLabels.btn3, tabLabels.btn4);
    GUI.drawSideButtonHints(renderer, files.empty() ? "" : tr(STR_DIR_UP), files.empty() ? "" : tr(STR_DIR_DOWN));
    HomeTabBar::draw(renderer, renderer.getScreenWidth(), renderer.getScreenHeight(), HomeTabBar::Browse);
    return;
  }

  const auto labels = mappedInput.mapLabels(backLabel, confirmLabel, files.empty() ? "" : tr(STR_DIR_UP),
                                            files.empty() ? "" : tr(STR_DIR_DOWN));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}

size_t FileBrowserActivity::findEntry(const std::string& name) const {
  const auto entry = std::find(files.begin(), files.end(), name);
  return entry != files.end() ? static_cast<size_t>(entry - files.begin()) : 0;
}
