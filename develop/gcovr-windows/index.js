/* GCOVR Custom JavaScript - Tree View & Interactivity */

(function() {
  'use strict';

  // Wait for DOM ready
  document.addEventListener('DOMContentLoaded', function() {
    initTheme();
    initSidebar();
    initSidebarResize();
    initMobileMenu();
    initFileTree();
    initNavOverride();
    initBreadcrumbs();
    initSearch();
    initFunctionRows();
    initSorting();
    initToggleButtons();
    initCoverageNav();
    initTreeControls();
    initViewToggle();
    initSettingsDropdown();
    initTlaNavigation();
    initLineHighlight();
    initColumnToggles();
    initPopupResize();
    initFileNavTooltips();
    initFileNavKeys();
    initFunctionListPersistence();

    // Reveal page now that all init is done
    document.documentElement.classList.remove('no-transitions');

    // Prefetch linked pages on hover for instant navigation
    initPrefetch();
  });

  // ===========================================
  // Breadcrumb Links
  // ===========================================

  // Find a node in the tree by its link (HTML filename) and return
  // the full ancestor path as an array of nodes from root to target.
  function findPathInTree(nodes, targetLink) {
    for (var i = 0; i < nodes.length; i++) {
      var node = nodes[i];
      if (node.link === targetLink) {
        return [node];
      }
      if (node.children) {
        var childPath = findPathInTree(node.children, targetLink);
        if (childPath) {
          return [node].concat(childPath);
        }
      }
    }
    return null;
  }

  function initBreadcrumbs() {
    var currentSpan = document.querySelector('.breadcrumb .current');
    if (!currentSpan || !window.GCOVR_TREE_DATA) {
      if (currentSpan) currentSpan.classList.add('ready');
      return;
    }

    // Find current page in tree by its HTML filename — this is unambiguous
    // since each page only appears once in the tree.
    var currentPage = window.location.pathname.split('/').pop() || 'index.html';
    var treePath = findPathInTree(window.GCOVR_TREE_DATA, currentPage);

    if (!treePath || treePath.length === 0) {
      currentSpan.classList.add('ready');
      return;
    }

    // Build breadcrumb from the tree path (ancestor nodes → current node)
    var fragment = document.createDocumentFragment();
    var matchedSegments = [];

    // Fill an element with the segments of a (possibly joined) name like
    // "boost/url", rendering "boost", a separator, "url". Used so a joined
    // directory shows its segments inline yet remains one hyperlink target.
    function appendSegments(parentEl, name) {
      var segments = name.split('/');
      for (var k = 0; k < segments.length; k++) {
        if (k > 0) {
          var inner = document.createElement('span');
          inner.className = 'separator';
          inner.textContent = '/';
          parentEl.appendChild(inner);
        }
        parentEl.appendChild(document.createTextNode(segments[k]));
      }
    }

    for (var i = 0; i < treePath.length; i++) {
      var node = treePath[i];
      var isLast = (i === treePath.length - 1);

      if (i > 0) {
        var sep = document.createElement('span');
        sep.className = 'separator';
        sep.textContent = '/';
        fragment.appendChild(sep);
      }

      matchedSegments.push(node.name);

      if (node.link && !isLast) {
        var a = document.createElement('a');
        a.href = node.link;
        appendSegments(a, node.name);
        fragment.appendChild(a);
      } else {
        var span = document.createElement('span');
        span.className = 'current-file';
        appendSegments(span, node.name);
        fragment.appendChild(span);
      }
    }

    currentSpan.innerHTML = '';
    currentSpan.appendChild(fragment);
    currentSpan.classList.add('ready');

    // Update source-filename to match breadcrumb path
    var sourceFilename = document.querySelector('.source-filename');
    if (sourceFilename) {
      sourceFilename.textContent = matchedSegments.join('/');
    }
  }

  // ===========================================
  // Theme Toggle
  // ===========================================

  function initTheme() {
    const toggle = document.getElementById('theme-toggle');
    const iconSun = toggle ? toggle.querySelector('.icon-sun') : null;
    const iconMoon = toggle ? toggle.querySelector('.icon-moon') : null;

    // Get system preference
    function getSystemTheme() {
      return window.matchMedia('(prefers-color-scheme: light)').matches ? 'light' : 'dark';
    }

    // Get effective theme: saved preference or OS default
    function getEffectiveTheme() {
      var saved = localStorage.getItem('gcovr-theme');
      return (saved === 'light' || saved === 'dark') ? saved : getSystemTheme();
    }

    // Apply theme to document
    function applyTheme(theme) {
      document.documentElement.setAttribute('data-theme', theme);
      if (iconSun) iconSun.style.display = (theme === 'dark') ? 'block' : 'none';
      if (iconMoon) iconMoon.style.display = (theme === 'light') ? 'block' : 'none';
    }

    // Apply current theme
    applyTheme(getEffectiveTheme());

    // Listen for system theme changes — only apply if no stored preference
    window.matchMedia('(prefers-color-scheme: light)').addEventListener('change', function() {
      var saved = localStorage.getItem('gcovr-theme');
      if (saved !== 'light' && saved !== 'dark') {
        applyTheme(getSystemTheme());
      }
    });

    // Toggle between light and dark on click
    if (toggle) {
      toggle.addEventListener('click', function() {
        var current = getEffectiveTheme();
        var next = (current === 'dark') ? 'light' : 'dark';
        localStorage.setItem('gcovr-theme', next);
        applyTheme(next);
      });
    }
  }

  // ===========================================
  // Tree Controls (Expand/Collapse All)
  // ===========================================

  function initTreeControls() {
    var expandBtn = document.getElementById('expand-all');
    var collapseBtn = document.getElementById('collapse-all');

    if (expandBtn) {
      expandBtn.addEventListener('click', function() {
        document.querySelectorAll('.tree-item').forEach(function(item) {
          if (!item.classList.contains('no-children')) {
            item.classList.add('expanded');
            var toggle = item.querySelector(':scope > .tree-item-header > .tree-folder-toggle');
            if (toggle) toggle.textContent = '−';
          }
        });
        saveExpandedFolders();
      });
    }

    if (collapseBtn) {
      collapseBtn.addEventListener('click', function() {
        document.querySelectorAll('.tree-item').forEach(function(item) {
          item.classList.remove('expanded');
          var toggle = item.querySelector(':scope > .tree-item-header > .tree-folder-toggle');
          if (toggle) toggle.textContent = '+';
        });
        saveExpandedFolders();
      });
    }
  }

  // ===========================================
  // Sidebar Toggle
  // ===========================================

  function initSidebar() {
    const sidebar = document.getElementById('sidebar');
    const toggle = document.getElementById('sidebar-toggle');
    const header = sidebar ? sidebar.querySelector('.sidebar-header') : null;

    if (!sidebar) return;

    // Load saved state
    const isCollapsed = localStorage.getItem('sidebar-collapsed') === 'true';
    if (isCollapsed) {
      sidebar.classList.add('collapsed');
    }

    // Toggle button
    if (toggle) {
      toggle.addEventListener('click', function() {
        sidebar.classList.toggle('collapsed');
        sidebar.classList.remove('hover-expand');
        var isNowCollapsed = sidebar.classList.contains('collapsed');
        localStorage.setItem('sidebar-collapsed', isNowCollapsed);
        // Restore custom width when un-collapsing
        if (!isNowCollapsed) {
          var savedWidth = localStorage.getItem('gcovr-sidebar-width');
          if (savedWidth) {
            document.documentElement.style.setProperty('--sidebar-width', savedWidth + 'px');
          }
        }
      });
    }

    // Hover expand - expands when hovering sidebar content (not header or no-expand zones)
    var hoverTimeout = null;
    var HOVER_DELAY = 150; // ms delay before expanding
    var isOverContent = false;

    // Check if element is within a no-expand zone
    function isInNoExpandZone(el) {
      while (el && el !== sidebar) {
        if (el.classList && el.classList.contains('no-expand')) {
          return true;
        }
        el = el.parentElement;
      }
      return false;
    }

    function scheduleExpand() {
      if (hoverTimeout) return; // already scheduled
      if (sidebar.classList.contains('hover-expand')) return; // already expanded
      hoverTimeout = setTimeout(function() {
        if (isOverContent) {
          sidebar.classList.add('hover-expand');
        }
        hoverTimeout = null;
      }, HOVER_DELAY);
    }

    function cancelExpand() {
      if (hoverTimeout) {
        clearTimeout(hoverTimeout);
        hoverTimeout = null;
      }
      sidebar.classList.remove('hover-expand');
    }

    sidebar.addEventListener('mouseenter', function(e) {
      if (!sidebar.classList.contains('collapsed')) return;
      // Check if entering over content area (not header or no-expand zones)
      if (!header.contains(e.target) && !isInNoExpandZone(e.target)) {
        isOverContent = true;
        scheduleExpand();
      }
    });

    sidebar.addEventListener('mousemove', function(e) {
      if (!sidebar.classList.contains('collapsed')) return;
      var wasOverContent = isOverContent;
      isOverContent = !header.contains(e.target) && !isInNoExpandZone(e.target);

      if (isOverContent && !wasOverContent && !sidebar.classList.contains('hover-expand')) {
        scheduleExpand();
      }
    });

    sidebar.addEventListener('mouseleave', function() {
      isOverContent = false;
      cancelExpand();
    });
  }

  // ===========================================
  // Sidebar Resize
  // ===========================================

  function initSidebarResize() {
    var sidebar = document.getElementById('sidebar');
    var handle = document.getElementById('sidebar-resize-handle');
    if (!sidebar || !handle) return;

    var MIN_WIDTH = 200;
    var startX, startWidth;

    // Restore saved width
    var savedWidth = localStorage.getItem('gcovr-sidebar-width');
    if (savedWidth && !sidebar.classList.contains('collapsed')) {
      var w = parseInt(savedWidth, 10);
      if (w >= MIN_WIDTH) {
        document.documentElement.style.setProperty('--sidebar-width', w + 'px');
      }
    }

    function getMaxWidth() {
      return Math.floor(window.innerWidth * 0.5);
    }

    function onMouseMove(e) {
      var newWidth = startWidth + (e.clientX - startX);
      var maxW = getMaxWidth();
      if (newWidth < MIN_WIDTH) newWidth = MIN_WIDTH;
      if (newWidth > maxW) newWidth = maxW;
      document.documentElement.style.setProperty('--sidebar-width', newWidth + 'px');
    }

    function onMouseUp() {
      document.body.classList.remove('sidebar-resizing');
      document.removeEventListener('mousemove', onMouseMove);
      document.removeEventListener('mouseup', onMouseUp);
      // Save the current width
      var computed = parseInt(getComputedStyle(sidebar).width, 10);
      localStorage.setItem('gcovr-sidebar-width', computed);
    }

    handle.addEventListener('mousedown', function(e) {
      if (sidebar.classList.contains('collapsed')) return;
      e.preventDefault();
      startX = e.clientX;
      startWidth = parseInt(getComputedStyle(sidebar).width, 10);
      document.body.classList.add('sidebar-resizing');
      document.addEventListener('mousemove', onMouseMove);
      document.addEventListener('mouseup', onMouseUp);
    });

    // Double-click to reset to default width
    var DEFAULT_WIDTH = 320;
    handle.addEventListener('dblclick', function() {
      if (sidebar.classList.contains('collapsed')) return;
      document.documentElement.style.setProperty('--sidebar-width', DEFAULT_WIDTH + 'px');
      localStorage.setItem('gcovr-sidebar-width', DEFAULT_WIDTH);
    });
  }

  // ===========================================
  // Mobile Menu
  // ===========================================

  function initMobileMenu() {
    var sidebar = document.getElementById('sidebar');
    var menuBtn = document.getElementById('mobile-menu-btn');
    var backdrop = document.getElementById('sidebar-backdrop');

    if (!menuBtn || !sidebar) return;

    // Open sidebar on hamburger click
    menuBtn.addEventListener('click', function() {
      sidebar.classList.add('mobile-open');
    });

    // Close on backdrop click
    if (backdrop) {
      backdrop.addEventListener('click', function() {
        sidebar.classList.remove('mobile-open');
      });
    }

    // Close when clicking a navigation link
    sidebar.addEventListener('click', function(e) {
      if (e.target.closest('a[href]')) {
        sidebar.classList.remove('mobile-open');
      }
    });

    // Close on escape key
    document.addEventListener('keydown', function(e) {
      if (e.key === 'Escape' && sidebar.classList.contains('mobile-open')) {
        sidebar.classList.remove('mobile-open');
      }
    });
  }

  // ===========================================
  // File Tree - Load from tree.json
  // ===========================================

  function initFileTree() {
    var treeContainer = document.getElementById('file-tree');
    if (!treeContainer) return;

    renderTree(treeContainer, window.GCOVR_TREE_DATA);
  }

  // Save expanded folder paths to localStorage
  function saveExpandedFolders() {
    var paths = [];
    document.querySelectorAll('.tree-item.expanded[data-tree-path]').forEach(function(el) {
      paths.push(el.getAttribute('data-tree-path'));
    });
    localStorage.setItem('gcovr-expanded-folders', JSON.stringify(paths));
  }

  function renderTree(container, tree) {
    container.innerHTML = '';

    if (!tree || tree.length === 0) {
      container.innerHTML = '<div class="tree-loading">No files found</div>';
      return;
    }

    tree.forEach(function(item) {
      container.appendChild(createTreeItem(item, ''));
    });

    // Auto-expand to current file and highlight it
    expandToCurrentFile(container);
  }

  function expandToCurrentFile(container) {
    // Get current page filename
    var currentPage = window.location.pathname.split('/').pop() || 'index.html';

    // Find the link matching current page
    var currentLink = container.querySelector('a[href="' + currentPage + '"]');

    if (currentLink) {
      // Mark as active
      var treeItem = currentLink.closest('.tree-item');
      if (treeItem) {
        treeItem.classList.add('active');
      }

      // Expand all parent folders
      var parent = currentLink.closest('.tree-children');
      while (parent) {
        var parentItem = parent.closest('.tree-item');
        if (parentItem) {
          parentItem.classList.add('expanded');
          var toggle = parentItem.querySelector(':scope > .tree-item-header > .tree-folder-toggle');
          if (toggle) toggle.textContent = '−';
        }
        parent = parentItem ? parentItem.parentElement.closest('.tree-children') : null;
      }
    }

    // Restore previously expanded folders from localStorage
    try {
      var saved = localStorage.getItem('gcovr-expanded-folders');
      if (saved) {
        var paths = JSON.parse(saved);
        paths.forEach(function(path) {
          var el = container.querySelector('.tree-item[data-tree-path="' + CSS.escape(path) + '"]');
          if (el && !el.classList.contains('no-children')) {
            el.classList.add('expanded');
            var toggle = el.querySelector(':scope > .tree-item-header > .tree-folder-toggle');
            if (toggle) toggle.textContent = '−';
          }
        });
      }
    } catch (e) {
      // Ignore localStorage errors
    }

    // Scroll active item into view instantly
    if (currentLink) {
      currentLink.scrollIntoView({ block: 'center', behavior: 'instant' });
    }
  }

  // Clean relative path prefixes like '../../../' from names
  function cleanPathName(name) {
    if (!name) return 'unknown';
    // Remove leading ./ or ../
    while (name.indexOf('./') === 0 || name.indexOf('../') === 0) {
      if (name.indexOf('./') === 0) {
        name = name.substring(2);
      } else if (name.indexOf('../') === 0) {
        name = name.substring(3);
      }
    }
    return name || 'unknown';
  }

  // Get just the filename from a path
  function getDisplayName(name) {
    var cleaned = cleanPathName(name);
    var lastSlash = cleaned.lastIndexOf('/');
    return lastSlash >= 0 ? cleaned.substring(lastSlash + 1) : cleaned;
  }

  function createTreeItem(item, parentPath) {
    var hasChildren = item.children && item.children.length > 0;
    var isDirectory = item.isDirectory || hasChildren;
    var cleanedName = cleanPathName(item.name);
    var treePath = parentPath ? (parentPath + '/' + cleanedName) : cleanedName;

    var div = document.createElement('div');
    div.className = 'tree-item' + (isDirectory ? ' is-folder' : '') + (hasChildren ? '' : ' no-children');
    div.setAttribute('data-tree-path', treePath);

    var header = document.createElement('div');
    header.className = 'tree-item-header';
    var toggle = null;

    // Toggle button (+/-) for folders with children
    if (hasChildren) {
      toggle = document.createElement('button');
      toggle.className = 'tree-folder-toggle';
      toggle.textContent = '+';
      toggle.setAttribute('aria-label', 'Toggle folder');
      toggle.addEventListener('click', function(e) {
        e.stopPropagation();
        e.preventDefault();
        var isExpanded = div.classList.toggle('expanded');
        toggle.textContent = isExpanded ? '−' : '+';
        saveExpandedFolders();
      });
      header.appendChild(toggle);

      // Make entire header clickable to expand/collapse
      header.style.cursor = 'pointer';
      header.addEventListener('click', function(e) {
        // If clicking directly on a link, let it navigate
        if (e.target.closest('a')) return;
        e.preventDefault();
        var isExpanded = div.classList.toggle('expanded');
        toggle.textContent = isExpanded ? '−' : '+';
        saveExpandedFolders();
      });
    } else {
      var spacer = document.createElement('span');
      spacer.className = 'tree-spacer';
      header.appendChild(spacer);
    }

    // Icon - different for folders vs files
    var icon = document.createElement('span');
    if (isDirectory) {
      icon.className = 'tree-icon tree-icon-folder';
      icon.innerHTML = '<svg viewBox="0 0 16 16" width="16" height="16"><path fill="currentColor" d="M1.75 1A1.75 1.75 0 000 2.75v10.5C0 14.216.784 15 1.75 15h12.5A1.75 1.75 0 0016 13.25v-8.5A1.75 1.75 0 0014.25 3H7.5a.25.25 0 01-.2-.1l-.9-1.2C6.07 1.26 5.55 1 5 1H1.75z"/></svg>';
    } else {
      icon.className = 'tree-icon tree-icon-file';
      icon.innerHTML = '<svg viewBox="0 0 16 16" width="16" height="16"><path fill="currentColor" d="M3.75 1.5a.25.25 0 00-.25.25v12.5c0 .138.112.25.25.25h9.5a.25.25 0 00.25-.25V6h-2.75A1.75 1.75 0 019 4.25V1.5H3.75zm6.75.062V4.25c0 .138.112.25.25.25h2.688l-2.938-2.938zM2 1.75C2 .784 2.784 0 3.75 0h6.586c.464 0 .909.184 1.237.513l2.914 2.914c.329.328.513.773.513 1.237v9.586A1.75 1.75 0 0113.25 16h-9.5A1.75 1.75 0 012 14.25V1.75z"/></svg>';
    }
    header.appendChild(icon);

    // Label (with link if available)
    // Use the full cleaned name so joined-dir entries like "boost/url"
    // display as a single multi-segment label in the sidebar.
    var displayName = cleanPathName(item.name);
    var tooltipText = cleanPathName(item.fullPath || item.name);
    var label = document.createElement('span');
    label.className = 'tree-label';
    label.title = tooltipText;
    if (item.link) {
      var link = document.createElement('a');
      link.href = item.link;
      link.textContent = displayName;
      link.title = tooltipText;
      label.appendChild(link);
    } else {
      label.textContent = displayName;
    }
    header.appendChild(label);

    div.appendChild(header);

    // Children container (for expand/collapse)
    if (hasChildren) {
      var childrenWrapper = document.createElement('div');
      childrenWrapper.className = 'tree-children';

      var childrenInner = document.createElement('div');
      childrenInner.className = 'tree-children-inner';
      item.children.forEach(function(child) {
        childrenInner.appendChild(createTreeItem(child, treePath));
      });

      childrenWrapper.appendChild(childrenInner);
      div.appendChild(childrenWrapper);
    }

    return div;
  }

  // ===========================================
  // Search
  // ===========================================

  function initSearch() {
    const searchInput = document.getElementById('file-search');
    const fileTree = document.getElementById('file-tree');
    const clearBtn = document.getElementById('search-clear');
    const searchContainer = searchInput ? searchInput.closest('.sidebar-search') : null;
    if (!searchInput || !fileTree) return;

    // Store pre-search expanded state so we can restore it
    var preSearchExpanded = null;

    // Create no-results message
    var noResults = document.createElement('div');
    noResults.className = 'search-no-results';
    noResults.textContent = 'No matching files';
    noResults.style.display = 'none';
    fileTree.appendChild(noResults);

    function updateClearButton() {
      if (searchContainer) {
        searchContainer.classList.toggle('has-query', searchInput.value.trim() !== '');
      }
    }

    // Clear button
    if (clearBtn) {
      clearBtn.addEventListener('click', function() {
        searchInput.value = '';
        sessionStorage.removeItem('gcovr-search');
        updateClearButton();
        performSearch('');
        searchInput.focus();
      });
    }

    var debounceTimer = null;
    searchInput.addEventListener('input', function() {
      updateClearButton();
      clearTimeout(debounceTimer);
      debounceTimer = setTimeout(function() {
        var val = searchInput.value;
        if (val.trim() !== '') {
          sessionStorage.setItem('gcovr-search', val);
        } else {
          sessionStorage.removeItem('gcovr-search');
        }
        performSearch(val);
      }, 150);
    });

    // Restore search state from sessionStorage on page load (synchronous
    // since initFileTree has already built the tree before initSearch runs)
    var savedSearch = sessionStorage.getItem('gcovr-search');
    if (savedSearch) {
      searchInput.value = savedSearch;
      updateClearButton();
      performSearch(savedSearch);
    }

    function performSearch(value) {
      var query = value.toLowerCase().trim();
      var allItems = fileTree.querySelectorAll('.tree-item');

      // Clear all highlights
      fileTree.querySelectorAll('.search-highlight').forEach(function(mark) {
        var parent = mark.parentNode;
        parent.replaceChild(document.createTextNode(mark.textContent), mark);
        parent.normalize();
      });

      // If query is empty, restore original state
      if (query === '') {
        noResults.style.display = 'none';
        allItems.forEach(function(item) {
          item.style.display = '';
          item.classList.remove('search-match');
        });
        // Restore pre-search expanded state
        if (preSearchExpanded !== null) {
          allItems.forEach(function(item) {
            var path = item.getAttribute('data-tree-path');
            var toggle = item.querySelector(':scope > .tree-item-header > .tree-folder-toggle');
            if (toggle) {
              if (preSearchExpanded.indexOf(path) >= 0) {
                item.classList.add('expanded');
                toggle.textContent = '\u2212';
              } else {
                item.classList.remove('expanded');
                toggle.textContent = '+';
              }
            }
          });
          preSearchExpanded = null;
        }
        return;
      }

      // Save expanded state before first search
      if (preSearchExpanded === null) {
        preSearchExpanded = [];
        allItems.forEach(function(item) {
          if (item.classList.contains('expanded')) {
            preSearchExpanded.push(item.getAttribute('data-tree-path'));
          }
        });
      }

      // Determine which items match (check full path and display name)
      var matchSet = new Set();

      allItems.forEach(function(item) {
        var path = (item.getAttribute('data-tree-path') || '').toLowerCase();
        var label = item.querySelector(':scope > .tree-item-header > .tree-label');
        var text = label ? label.textContent.toLowerCase() : '';
        if (path.includes(query) || text.includes(query)) {
          matchSet.add(item);
        }
      });

      // Also mark all ancestor items of matches as visible
      var visibleSet = new Set(matchSet);
      matchSet.forEach(function(item) {
        var parent = item.parentElement;
        while (parent && parent !== fileTree) {
          if (parent.classList && parent.classList.contains('tree-item')) {
            visibleSet.add(parent);
          }
          parent = parent.parentElement;
        }
      });

      // Apply visibility, expand parents of matches, highlight text
      var anyVisible = false;
      allItems.forEach(function(item) {
        var isVisible = visibleSet.has(item);
        item.style.display = isVisible ? '' : 'none';
        item.classList.toggle('search-match', matchSet.has(item));

        if (isVisible) {
          anyVisible = true;
          // Auto-expand folders that contain matches
          var toggle = item.querySelector(':scope > .tree-item-header > .tree-folder-toggle');
          if (toggle && visibleSet.has(item) && !matchSet.has(item) || (toggle && matchSet.has(item) && item.classList.contains('is-folder'))) {
            item.classList.add('expanded');
            toggle.textContent = '\u2212';
          }
        }

        // Highlight matched text in label
        if (matchSet.has(item)) {
          var label = item.querySelector(':scope > .tree-item-header > .tree-label');
          if (label) {
            highlightText(label, query);
          }
        }
      });

      noResults.style.display = anyVisible ? 'none' : '';
    }

    function highlightText(container, query) {
      // Walk text nodes inside the label (may be inside an <a> tag)
      var walker = document.createTreeWalker(container, NodeFilter.SHOW_TEXT, null, false);
      var textNodes = [];
      while (walker.nextNode()) {
        textNodes.push(walker.currentNode);
      }
      textNodes.forEach(function(node) {
        var text = node.textContent;
        var lowerText = text.toLowerCase();
        var idx = lowerText.indexOf(query);
        if (idx === -1) return;

        var frag = document.createDocumentFragment();
        var lastIdx = 0;
        while (idx !== -1) {
          if (idx > lastIdx) {
            frag.appendChild(document.createTextNode(text.substring(lastIdx, idx)));
          }
          var mark = document.createElement('mark');
          mark.className = 'search-highlight';
          mark.textContent = text.substring(idx, idx + query.length);
          frag.appendChild(mark);
          lastIdx = idx + query.length;
          idx = lowerText.indexOf(query, lastIdx);
        }
        if (lastIdx < text.length) {
          frag.appendChild(document.createTextNode(text.substring(lastIdx)));
        }
        node.parentNode.replaceChild(frag, node);
      });
    }
  }

  // ===========================================
  // Progressive Function Row Rendering
  // ===========================================

  function initFunctionRows() {
    if (!window.GCOVR_FUNCTION_DATA) return;

    var config = window.__functionsPageConfig || {};
    var data = window.GCOVR_FUNCTION_DATA;
    var container = document.querySelector('.functions-body');
    var loadingEl = document.getElementById('functions-loading');
    var showBranches = config.showBranches;
    var showConditions = config.showConditions;
    var showDecisions = config.showDecisions;
    var showCalls = config.showCalls;
    var currentFile = config.htmlFilename || '';

    if (data.length === 0) {
      if (loadingEl) loadingEl.remove();
      return;
    }

    // --- Virtual scrolling setup ---
    var ROW_HEIGHT = 52;
    var BUFFER = 10;
    var visibleCount = Math.max(30, Math.ceil(container.clientHeight / ROW_HEIGHT) + BUFFER * 2);
    var viewport, visibleEl;
    var lastStartIdx = -1;

    window.addEventListener('resize', function() {
      visibleCount = Math.max(30, Math.ceil(container.clientHeight / ROW_HEIGHT) + BUFFER * 2);
      lastStartIdx = -1;
      renderVisible();
    });


    function entryKey(entry) {
      return entry.name + '|' + entry.filename + ':' + entry.line;
    }

    function el(tag, cls, text) {
      var node = document.createElement(tag);
      if (cls) node.className = cls;
      if (text !== undefined) node.textContent = text;
      return node;
    }

    function createRow(entry) {
      var row = el('div', 'function-row');
      if (highlightKey && entryKey(entry) === highlightKey) {
        row.classList.add('function-row-visited');
      }

      // col-function
      var colFn = el('div', 'col-function');
      var a = document.createElement('a');
      a.href = entry.html_filename + '#L' + entry.line;
      a.appendChild(el('span', 'function-name', entry.name));
      a.appendChild(el('span', 'function-location', entry.filename + ':' + entry.line));
      colFn.appendChild(a);
      row.appendChild(colFn);

      // col-calls
      var colCalls = el('div', 'col-calls');
      var callSpan;
      if (entry.excluded) {
        callSpan = el('span', 'excluded', 'excluded');
      } else if (entry.execution_count === 0) {
        callSpan = el('span', 'not-called', 'not called');
      } else {
        callSpan = el('span', 'called', entry.execution_count + 'x');
      }
      colCalls.appendChild(callSpan);
      row.appendChild(colCalls);

      // col-lines
      row.appendChild(el('div', 'col-lines', entry.line_coverage + '%'));

      // col-branches (optional)
      if (showBranches) {
        row.appendChild(el('div', 'col-branches', entry.branch_coverage + '%'));
      }

      // col-conditions (optional)
      if (showConditions) {
        row.appendChild(el('div', 'col-conditions', entry.condition_coverage + '%'));
      }

      // col-decisions (optional)
      if (showDecisions) {
        row.appendChild(el('div', 'col-decisions', entry.decision_coverage + '%'));
      }

      // col-calls (optional)
      if (showCalls) {
        row.appendChild(el('div', 'col-calls', entry.call_coverage + '%'));
      }

      return row;
    }

    function setupVirtualScroll() {
      if (loadingEl) loadingEl.remove();

      viewport = document.createElement('div');
      viewport.className = 'functions-viewport';
      viewport.style.height = (data.length * ROW_HEIGHT) + 'px';

      visibleEl = document.createElement('div');
      visibleEl.className = 'functions-visible';

      viewport.appendChild(visibleEl);
      container.appendChild(viewport);
    }

    function renderVisible() {
      var scrollTop = container.scrollTop;
      var startIdx = Math.max(0, Math.floor(scrollTop / ROW_HEIGHT) - BUFFER);
      var endIdx = Math.min(data.length, startIdx + visibleCount + BUFFER);

      // Skip re-render if the window hasn't shifted
      if (startIdx === lastStartIdx) return;
      lastStartIdx = startIdx;

      visibleEl.style.top = (startIdx * ROW_HEIGHT) + 'px';

      var frag = document.createDocumentFragment();
      for (var i = startIdx; i < endIdx; i++) {
        frag.appendChild(createRow(data[i]));
      }
      visibleEl.replaceChildren(frag);
    }

    // --- Scroll listener (rAF-throttled) ---
    var ticking = false;
    container.addEventListener('scroll', function() {
      if (!ticking) {
        requestAnimationFrame(function() { renderVisible(); ticking = false; });
        ticking = true;
      }
    });

    // --- Save state on navigation for back-button restore ---
    var highlightKey = null;
    container.addEventListener('click', function(e) {
      var row = e.target.closest('.function-row');
      if (!row) return;
      var link = row.querySelector('a');
      if (!link) return;
      var nameEl = row.querySelector('.function-name');
      var locEl = row.querySelector('.function-location');
      if (nameEl && locEl) {
        sessionStorage.setItem('gcovr-functions-clicked', nameEl.textContent + '|' + locEl.textContent);
      }
      sessionStorage.setItem('gcovr-functions-scrollTop', String(container.scrollTop));
    });

    // --- Data-level sorting ---
    function sortData(key, ascending) {
      data.sort(function(a, b) {
        var aVal, bVal;
        switch (key) {
          case 'filename': aVal = a.filename; bVal = b.filename; break;
          case 'calls': aVal = a.excluded ? -1 : a.execution_count; bVal = b.excluded ? -1 : b.execution_count; break;
          case 'lines': aVal = parseFloat(a.line_coverage) || 0; bVal = parseFloat(b.line_coverage) || 0; break;
          case 'branches': aVal = parseFloat(a.branch_coverage) || 0; bVal = parseFloat(b.branch_coverage) || 0; break;
          case 'conditions': aVal = parseFloat(a.condition_coverage) || 0; bVal = parseFloat(b.condition_coverage) || 0; break;
          default: aVal = a.name; bVal = b.name;
        }
        if (typeof aVal === 'string' && typeof bVal === 'string') {
          return ascending ? aVal.localeCompare(bVal) : bVal.localeCompare(aVal);
        }
        return ascending ? aVal - bVal : bVal - aVal;
      });
      lastStartIdx = -1; // force re-render
      viewport.style.height = (data.length * ROW_HEIGHT) + 'px';
      renderVisible();
    }

    // Intercept sort clicks on functions-header before initSorting runs
    var funcHeaders = document.querySelectorAll('.functions-header .sortable');
    funcHeaders.forEach(function(header) {
      header.addEventListener('click', function(e) {
        e.stopPropagation();
        var sortKey = this.dataset.sort;
        var isAscending = this.classList.contains('sorted-ascending');

        // Update header classes
        funcHeaders.forEach(function(h) {
          h.classList.remove('sorted-ascending', 'sorted-descending');
        });
        this.classList.add(isAscending ? 'sorted-descending' : 'sorted-ascending');

        sortData(sortKey, !isAscending);
      }, true); // capture phase to beat initSorting
    });

    // --- Restore saved state (scroll + highlight) ---
    function restoreSavedState() {
      var saved = sessionStorage.getItem('gcovr-functions-clicked');
      if (saved !== null) {
        sessionStorage.removeItem('gcovr-functions-clicked');
        highlightKey = saved;
      }
      var scroll = sessionStorage.getItem('gcovr-functions-scrollTop');
      if (scroll !== null) {
        sessionStorage.removeItem('gcovr-functions-scrollTop');
        container.scrollTop = parseInt(scroll, 10);
      }
      if (saved !== null || scroll !== null) {
        lastStartIdx = -1;
        renderVisible();
      }
    }

    // --- Initialize ---
    data.sort(function(a, b) { return a.name.localeCompare(b.name); });

    setupVirtualScroll();
    renderVisible();
    restoreSavedState();

    // Also restore on bfcache navigation (browser Back button)
    window.addEventListener('pageshow', function(e) {
      if (e.persisted) restoreSavedState();
    });

    // Mark functions page so initSorting can skip it
    container.dataset.virtualScroll = 'true';
  }



  // ===========================================
  // Sorting
  // ===========================================

  function initSorting() {
    var headerSets = [
      {
        selector: '.file-list-header .sortable, .functions-header .sortable',
        getContainer: function() {
          return document.getElementById('file-list') || document.querySelector('.functions-body');
        },
        defaultSort: { key: 'filename', ascending: true }
      },
      {
        selector: '.source-function-header .sortable',
        getContainer: function() {
          return document.querySelector('.source-functions-list');
        },
        defaultSort: null
      }
    ];

    headerSets.forEach(function(set) {
      var headers = document.querySelectorAll(set.selector);
      if (!headers.length) return;

      headers.forEach(function(header) {
        header.addEventListener('click', function() {
          var sortKey = this.dataset.sort;
          var isAscending = this.classList.contains('sorted-ascending');

          headers.forEach(function(h) {
            h.classList.remove('sorted-ascending', 'sorted-descending');
          });

          this.classList.add(isAscending ? 'sorted-descending' : 'sorted-ascending');

          sortList(set.getContainer(), sortKey, !isAscending);
        });
      });

      if (set.defaultSort) {
        sortList(set.getContainer(), set.defaultSort.key, set.defaultSort.ascending);
      }
    });
  }

  function sortList(container, key, ascending) {
    if (!container) return;
    // Virtual scroll handles its own sorting
    if (container.dataset.virtualScroll) return;

    var headerEl = container.querySelector('.source-function-header, .file-list-header, .functions-header');
    var rows = Array.from(container.children).filter(function(el) { return el !== headerEl; });

    rows.sort(function(a, b) {
      // Directories always come first
      var aIsDir = a.classList.contains('directory');
      var bIsDir = b.classList.contains('directory');
      if (aIsDir && !bIsDir) return -1;
      if (!aIsDir && bIsDir) return 1;

      var aVal = a.dataset[key] || a.querySelector('[data-sort]')?.dataset.sort || '';
      var bVal = b.dataset[key] || b.querySelector('[data-sort]')?.dataset.sort || '';

      // Try to parse as numbers
      var aNum = parseFloat(aVal);
      var bNum = parseFloat(bVal);

      if (!isNaN(aNum) && !isNaN(bNum)) {
        return ascending ? aNum - bNum : bNum - aNum;
      }

      // String comparison
      return ascending ? aVal.localeCompare(bVal) : bVal.localeCompare(aVal);
    });

    rows.forEach(function(row) {
      container.appendChild(row);
    });
  }

  // ===========================================
  // Toggle Buttons (Coverage Lines)
  // ===========================================

  function initToggleButtons() {
    const buttons = document.querySelectorAll('.button_toggle_coveredLine, .button_toggle_uncoveredLine, .button_toggle_partialCoveredLine, .button_toggle_excludedLine');

    buttons.forEach(function(button) {
      var lineClass = button.value;
      if (!document.querySelector('.' + lineClass)) {
        button.disabled = true;
        button.classList.remove('show_' + lineClass);
        return;
      }
      button.addEventListener('click', function() {
        const lineClass = this.value;
        const showClass = 'show_' + lineClass;

        // Toggle the button state
        this.classList.toggle(showClass);

        // Toggle visibility of lines
        const lines = document.querySelectorAll('.' + lineClass);
        lines.forEach(function(line) {
          line.classList.toggle(showClass);
        });
        document.dispatchEvent(new CustomEvent('coverage-toggled'));
      });
    });

    // Also handle simpler toggle buttons
    const simpleToggles = document.querySelectorAll('.btn-toggle');
    simpleToggles.forEach(function(button) {
      button.addEventListener('click', function() {
        // Use data attribute to get line class (persists after toggle)
        const lineClass = this.dataset.lineClass;
        if (!lineClass) return;

        const showClass = 'show_' + lineClass;
        this.classList.toggle(showClass);
        const lines = document.querySelectorAll('.' + lineClass);
        lines.forEach(function(line) {
          line.classList.toggle(showClass);
        });
        document.dispatchEvent(new CustomEvent('coverage-toggled'));
      });
    });
  }

  // ===========================================
  // Coverage Navigation (prev/next uncovered)
  // ===========================================

  function initCoverageNav() {
    var prevBtn = document.getElementById('nav-prev');
    var nextBtn = document.getElementById('nav-next');
    var counter = document.getElementById('nav-counter');

    if (!prevBtn || !nextBtn || !counter) return;

    var gapLines = [];
    var currentIndex = -1;

    function collectGapLines() {
      var uncovered = document.querySelectorAll('tr.uncoveredLine.show_uncoveredLine');
      var partial = document.querySelectorAll('tr.partialCoveredLine.show_partialCoveredLine');
      var merged = [];
      var i;
      for (i = 0; i < uncovered.length; i++) merged.push(uncovered[i]);
      for (i = 0; i < partial.length; i++) merged.push(partial[i]);
      // Sort by DOM order
      merged.sort(function(a, b) {
        var pos = a.compareDocumentPosition(b);
        if (pos & Node.DOCUMENT_POSITION_FOLLOWING) return -1;
        if (pos & Node.DOCUMENT_POSITION_PRECEDING) return 1;
        return 0;
      });
      gapLines = merged;
      currentIndex = -1;
      updateCounter();
    }

    function updateCounter() {
      if (gapLines.length === 0) {
        counter.textContent = 'All lines covered';
        prevBtn.disabled = true;
        nextBtn.disabled = true;
      } else {
        var display = currentIndex >= 0 ? (currentIndex + 1) : 0;
        counter.textContent = display + ' / ' + gapLines.length;
        prevBtn.disabled = false;
        nextBtn.disabled = false;
      }
    }

    function navigateTo(index) {
      if (gapLines.length === 0) return;
      // Remove previous highlight
      var prev = document.querySelector('tr.source-line.nav-highlight');
      if (prev) prev.classList.remove('nav-highlight');

      currentIndex = index;
      var row = gapLines[currentIndex];
      row.scrollIntoView({ block: 'center', behavior: 'instant' });
      row.classList.add('nav-highlight');
      setTimeout(function() {
        row.classList.remove('nav-highlight');
      }, 1500);
      updateCounter();
    }

    function nextGap() {
      if (gapLines.length === 0) return;
      var next = currentIndex + 1;
      if (next >= gapLines.length) next = 0;
      navigateTo(next);
    }

    function prevGap() {
      if (gapLines.length === 0) return;
      var prev = currentIndex - 1;
      if (prev < 0) prev = gapLines.length - 1;
      navigateTo(prev);
    }

    prevBtn.addEventListener('click', prevGap);
    nextBtn.addEventListener('click', nextGap);

    document.addEventListener('keydown', function(e) {
      var tag = (e.target.tagName || '').toLowerCase();
      if (tag === 'input' || tag === 'textarea' || e.target.isContentEditable) return;
      if (e.key === 'n') nextGap();
      if (e.key === 'p') prevGap();
    });

    document.addEventListener('coverage-toggled', function() {
      collectGapLines();
    });

    collectGapLines();
  }

  // ===========================================
  // View Toggle (Nested / Flat)
  // ===========================================

  function initViewToggle() {
    var toggleContainer = document.getElementById('view-toggle');
    var fileList = document.getElementById('file-list');
    var appContainer = document.querySelector('.app-container');

    if (!toggleContainer) return;

    // Always show the toggle
    toggleContainer.style.display = '';

    var buttons = toggleContainer.querySelectorAll('.view-btn');
    var savedView = localStorage.getItem('gcovr-view-mode');

    function setActiveButton(view) {
      buttons.forEach(function(btn) {
        btn.classList.toggle('active', btn.dataset.view === view);
      });
    }

    // On non-directory pages (file/source views), still respect flat mode for sidebar
    if (!fileList) {
      if (appContainer && savedView === 'flat') {
        appContainer.classList.add('flat-mode');
        setActiveButton('flat');
      }

      // Allow toggling view mode from source pages
      buttons.forEach(function(btn) {
        btn.addEventListener('click', function() {
          var view = this.dataset.view;
          localStorage.setItem('gcovr-view-mode', view);
          setActiveButton(view);
          if (appContainer) {
            if (view === 'flat') {
              appContainer.classList.add('flat-mode');
            } else {
              appContainer.classList.remove('flat-mode');
              document.documentElement.classList.remove('early-flat-mode');
            }
          }
        });
      });
      return;
    }

    var originalNodes = null; // stash for restoring nested view

    function collectFlatFiles(nodes, parentPath) {
      var results = [];
      for (var i = 0; i < nodes.length; i++) {
        var node = nodes[i];
        var cleanedName = node.name;
        // Remove leading ./ or ../
        while (cleanedName.indexOf('./') === 0 || cleanedName.indexOf('../') === 0) {
          cleanedName = cleanedName.indexOf('./') === 0 ? cleanedName.substring(2) : cleanedName.substring(3);
        }
        var fullPath = parentPath ? (parentPath + '/' + cleanedName) : cleanedName;

        if (node.isDirectory && node.children && node.children.length > 0) {
          results = results.concat(collectFlatFiles(node.children, fullPath));
        } else if (!node.isDirectory) {
          var copy = {};
          for (var key in node) {
            if (node.hasOwnProperty(key)) copy[key] = node[key];
          }
          copy.fullPath = fullPath;
          results.push(copy);
        }
      }
      return results;
    }

    function buildFlatRow(file) {
      var row = document.createElement('div');
      row.className = 'file-row file';
      row.setAttribute('data-filename', file.fullPath);
      row.setAttribute('data-lines', file.linesCoverage || '0');
      row.setAttribute('data-functions', file.functionsCoverage || '');
      row.setAttribute('data-branches', file.branchesCoverage || '');

      // Col name
      var colName = document.createElement('div');
      colName.className = 'col-name';

      var icon = document.createElement('span');
      icon.className = 'file-icon';
      icon.innerHTML = '<svg viewBox="0 0 16 16" width="16" height="16"><path fill="currentColor" d="M3.75 1.5a.25.25 0 00-.25.25v12.5c0 .138.112.25.25.25h9.5a.25.25 0 00.25-.25V6h-2.75A1.75 1.75 0 019 4.25V1.5H3.75zm6.75.062V4.25c0 .138.112.25.25.25h2.688a.252.252 0 00-.011-.013l-2.914-2.914a.272.272 0 00-.013-.011zM2 1.75C2 .784 2.784 0 3.75 0h6.586c.464 0 .909.184 1.237.513l2.914 2.914c.329.328.513.773.513 1.237v9.586A1.75 1.75 0 0113.25 16h-9.5A1.75 1.75 0 012 14.25V1.75z"></path></svg>';
      colName.appendChild(icon);

      if (file.link) {
        var a = document.createElement('a');
        a.href = file.link;
        a.textContent = file.fullPath;
        a.title = file.fullPath;
        colName.appendChild(a);
      } else {
        var span = document.createElement('span');
        span.className = 'no-link';
        span.textContent = file.fullPath;
        span.title = file.fullPath;
        colName.appendChild(span);
      }
      row.appendChild(colName);

      // Col lines
      var colLines = document.createElement('div');
      colLines.className = 'col-lines';

      var barContainer = document.createElement('div');
      barContainer.className = 'coverage-bar-container';
      var bar = document.createElement('div');
      var linesCov = file.linesCoverage || '';
      var linesClass = file.linesClass || file.coverageClass || '';
      bar.className = 'coverage-bar ' + linesClass;
      bar.style.width = (linesCov && linesCov !== '-') ? linesCov + '%' : '0%';
      barContainer.appendChild(bar);
      colLines.appendChild(barContainer);

      var pct = document.createElement('span');
      pct.className = 'coverage-percent ' + linesClass;
      pct.textContent = (linesCov && linesCov !== '-') ? linesCov + '%' : '-';
      colLines.appendChild(pct);
      row.appendChild(colLines);

      // Check if container has the column
      var container = fileList.closest('.file-list-container');
      var hasBranches = !container || !container.classList.contains('no-branches');
      var hasConditions = !container || !container.classList.contains('no-conditions');
      var hasDecision = !container || !container.classList.contains('no-decisions');
      var hasCalls = !container || !container.classList.contains('no-calls');

      if (hasBranches) {
        var colBr = document.createElement('div');
        colBr.className = 'col-branches';
        var brVal = document.createElement('span');
        var brCov = file.branchesCoverage || '';
        var brClass = file.branchesClass || '';
        brVal.className = 'stat-value ' + brClass;
        brVal.textContent = (brCov && brCov !== '-') ? brCov + '%' : '-';
        colBr.appendChild(brVal);
        row.appendChild(colBr);
      }

      if (hasConditions) {
        var colCond = document.createElement('div');
        colCond.className = 'col-conditions';
        var condVal = document.createElement('span');
        var condCov = file.conditionsCoverage || '';
        var condClass = file.conditionsClass || '';
        condVal.className = 'stat-value ' + condClass;
        condVal.textContent = (condCov && condCov !== '-') ? condCov + '%' : '-';
        colCond.appendChild(condVal);
        row.appendChild(colCond);
      }

      if (hasDecision) {
        var colDec = document.createElement('div');
        colDec.className = 'col-decision';
        var decVal = document.createElement('span');
        var decCov = file.decisionCoverage || '';
        var decClass = file.decisionClass || '';
        decVal.className = 'stat-value ' + decClass;
        decVal.textContent = (decCov && decCov !== '-') ? decCov + '%' : '-';
        colDec.appendChild(decVal);
        row.appendChild(colDec);
      }

      var colFunc = document.createElement('div');
      colFunc.className = 'col-functions';
      var funcVal = document.createElement('span');
      var funcCov = file.functionsCoverage || '';
      var funcClass = file.functionsClass || '';
      funcVal.className = 'stat-value ' + funcClass;
      funcVal.textContent = (funcCov && funcCov !== '-') ? funcCov + '%' : '-';
      colFunc.appendChild(funcVal);
      row.appendChild(colFunc);

      if (hasCalls) {
        var colCalls = document.createElement('div');
        colCalls.className = 'col-calls';
        var callsVal = document.createElement('span');
        var callsCov = file.callsCoverage || '';
        var callsClass = file.callsClass || '';
        callsVal.className = 'stat-value ' + callsClass;
        callsVal.textContent = (callsCov && callsCov !== '-') ? callsCov + '%' : '-';
        colCalls.appendChild(callsVal);
        row.appendChild(colCalls);
      }


      return row;
    }

    function switchToFlat() {
      if (!window.GCOVR_TREE_DATA) return;

      // Stash original DOM nodes
      if (originalNodes === null) {
        originalNodes = document.createDocumentFragment();
        while (fileList.firstChild) {
          originalNodes.appendChild(fileList.firstChild);
        }
      }

      var flatFiles = collectFlatFiles(window.GCOVR_TREE_DATA, '');

      // Sort by coverage ascending (matching default)
      flatFiles.sort(function(a, b) {
        var aVal = parseFloat(a.coverage) || 0;
        var bVal = parseFloat(b.coverage) || 0;
        return aVal - bVal;
      });

      while (fileList.firstChild) {
        fileList.removeChild(fileList.firstChild);
      }
      for (var i = 0; i < flatFiles.length; i++) {
        fileList.appendChild(buildFlatRow(flatFiles[i]));
      }

      if (appContainer) appContainer.classList.add('flat-mode');
      setActiveButton('flat');
      localStorage.setItem('gcovr-view-mode', 'flat');
    }

    function switchToNested() {
      if (originalNodes !== null) {
        while (fileList.firstChild) {
          fileList.removeChild(fileList.firstChild);
        }
        fileList.appendChild(originalNodes);
        originalNodes = null;
      }
      if (appContainer) appContainer.classList.remove('flat-mode');
      document.documentElement.classList.remove('early-flat-mode');
      setActiveButton('nested');
      localStorage.setItem('gcovr-view-mode', 'nested');

      // Re-run sorting to maintain state
      sortList(document.getElementById('file-list') || document.querySelector('.functions-body'), 'filename', true);
    }

    buttons.forEach(function(btn) {
      btn.addEventListener('click', function() {
        var view = this.dataset.view;
        if (view === 'flat') {
          switchToFlat();
        } else {
          switchToNested();
        }
      });
    });

    // Apply saved preference on load
    if (savedView === 'flat') {
      // Defer to ensure tree data is loaded
      setTimeout(function() {
        switchToFlat();
      }, 0);
    }
  }

  // ===========================================
  // Settings Dropdown (mobile gear icon)
  // ===========================================

  function initSettingsDropdown() {
    var btn = document.getElementById('settings-btn');
    var dropdown = document.getElementById('settings-dropdown');
    var header = document.querySelector('.main-header');
    if (!btn || !dropdown || !header) return;

    var viewToggle = document.getElementById('view-toggle');
    var themeToggle = document.getElementById('theme-toggle');
    var isMobile = false;

    // Reference node: settings-btn, so we can insert before it when moving back
    function moveToDropdown() {
      if (viewToggle && viewToggle.parentNode !== dropdown) {
        dropdown.appendChild(viewToggle);
      }
      if (themeToggle && themeToggle.parentNode !== dropdown) {
        dropdown.appendChild(themeToggle);
      }
    }

    function moveToHeader() {
      // Insert before settings-btn so they appear in original order
      if (viewToggle && viewToggle.parentNode !== header) {
        header.insertBefore(viewToggle, btn);
      }
      if (themeToggle && themeToggle.parentNode !== header) {
        header.insertBefore(themeToggle, btn);
      }
    }

    function checkBreakpoint() {
      var nowMobile = window.innerWidth <= 1024;
      if (nowMobile === isMobile) return;
      isMobile = nowMobile;
      if (isMobile) {
        moveToDropdown();
      } else {
        dropdown.classList.remove('open');
        moveToHeader();
      }
    }

    // Toggle dropdown on button click
    btn.addEventListener('click', function(e) {
      e.stopPropagation();
      dropdown.classList.toggle('open');
    });

    // Close on outside click
    document.addEventListener('click', function(e) {
      if (!dropdown.contains(e.target) && e.target !== btn) {
        dropdown.classList.remove('open');
      }
    });

    // Close on Escape
    document.addEventListener('keydown', function(e) {
      if (e.key === 'Escape') {
        dropdown.classList.remove('open');
      }
    });

    // Respond to resize
    window.addEventListener('resize', checkBreakpoint);

    // Initial check
    checkBreakpoint();
  }

  // ===========================================
  // Popup Resize (only when overflowing)
  // ===========================================

  function initPopupResize() {
    var details = document.querySelectorAll('.branch-details, .condition-details, .decision-details, .call-details');
    if (details.length === 0) return;

    details.forEach(function(det) {
      det.addEventListener('toggle', function() {
        if (!det.open) return;
        var popup = det.querySelector('.branch-popup, .condition-popup, .decision-popup, .call-popup');
        if (!popup) return;
        // Check after render if content overflows
        requestAnimationFrame(function() {
          if (popup.scrollHeight > popup.clientHeight) {
            popup.classList.add('is-overflowing');
          } else {
            popup.classList.remove('is-overflowing');
          }
        });
      });
    });
  }

  // ===========================================
  // Nav Override (prev/next follows tree order)
  // ===========================================

  function initNavOverride() {
    if (!window.GCOVR_TREE_DATA) return;

    var navPrev = document.querySelectorAll('.nav-prev');
    var navNext = document.querySelectorAll('.nav-next');
    if (navPrev.length === 0 && navNext.length === 0) return;

    // DFS-flatten tree to collect file links in sidebar order
    function collectLinks(nodes) {
      var links = [];
      for (var i = 0; i < nodes.length; i++) {
        var node = nodes[i];
        if (node.isDirectory && node.children && node.children.length > 0) {
          links = links.concat(collectLinks(node.children));
        } else if (!node.isDirectory && node.link) {
          links.push(node.link);
        }
      }
      return links;
    }

    var fileLinks = collectLinks(window.GCOVR_TREE_DATA);
    if (fileLinks.length === 0) return;

    var currentPage = window.location.pathname.split('/').pop() || 'index.html';
    var idx = fileLinks.indexOf(currentPage);
    if (idx === -1) return;

    var prev = idx > 0 ? fileLinks[idx - 1] : null;
    var next = idx < fileLinks.length - 1 ? fileLinks[idx + 1] : null;

    function updateNavLinks(els, href) {
      for (var i = 0; i < els.length; i++) {
        var el = els[i];
        if (href) {
          // Enable: ensure it's an <a> with the correct href
          if (el.tagName === 'A') {
            el.setAttribute('href', href);
          } else {
            // Replace disabled <span> with an <a>
            var a = document.createElement('a');
            a.className = el.className.replace(/\bdisabled\b/, '').trim();
            a.href = href;
            a.title = el.title;
            while (el.firstChild) a.appendChild(el.firstChild);
            el.parentNode.replaceChild(a, el);
          }
        } else {
          // Disable: ensure it's a <span> with disabled class
          if (el.tagName === 'A') {
            var span = document.createElement('span');
            span.className = el.className + ' disabled';
            span.title = el.title;
            while (el.firstChild) span.appendChild(el.firstChild);
            el.parentNode.replaceChild(span, el);
          } else {
            el.classList.add('disabled');
          }
        }
      }
    }

    updateNavLinks(navPrev, prev);
    updateNavLinks(navNext, next);
  }

  // ===========================================
  // TLA Navigation (HIT/MIS/PAR links)
  // ===========================================

  function initTlaNavigation() {
    var rows = document.querySelectorAll('.source-line');
    if (rows.length === 0) return;

    // Classify each row by coverage type
    var COV_CLASSES = ['coveredLine', 'uncoveredLine', 'partialCoveredLine'];
    var LABELS = { coveredLine: 'HIT', uncoveredLine: 'MIS', partialCoveredLine: 'PAR' };
    var CSS_CLASSES = { coveredLine: 'tla-hit', uncoveredLine: 'tla-mis', partialCoveredLine: 'tla-par' };

    // Build list of groups: contiguous runs of the same coverage class
    var groups = []; // { type, firstRow }
    var prevType = null;

    for (var i = 0; i < rows.length; i++) {
      var row = rows[i];
      var type = null;
      for (var j = 0; j < COV_CLASSES.length; j++) {
        if (row.classList.contains(COV_CLASSES[j])) {
          type = COV_CLASSES[j];
          break;
        }
      }
      if (type === null) {
        prevType = null;
        continue;
      }
      if (type !== prevType) {
        groups.push({ type: type, firstRow: row });
        prevType = type;
      }
    }

    if (groups.length === 0) return;

    // Determine the anchor prefix used in this page
    var sampleAnchor = rows[0].querySelector('.col-lineno a');
    var anchorPrefix = '';
    if (sampleAnchor) {
      var id = sampleAnchor.id;
      var idx = id.indexOf('l');
      if (idx > 0) {
        anchorPrefix = id.substring(0, idx);
      }
    }

    // For each group, find the line number from its first row
    function getLineNo(row) {
      var a = row.querySelector('.col-lineno a');
      return a ? a.textContent.trim() : '';
    }

    // Build per-type lists for wrap-around linking
    var byType = {};
    for (var i = 0; i < groups.length; i++) {
      var g = groups[i];
      if (!byType[g.type]) byType[g.type] = [];
      byType[g.type].push(i);
    }

    // For each group, compute next group index of same type
    var nextGroupIdx = new Array(groups.length);
    for (var type in byType) {
      var indices = byType[type];
      for (var k = 0; k < indices.length; k++) {
        var nextK = (k + 1) % indices.length;
        nextGroupIdx[indices[k]] = indices[nextK];
      }
    }

    // Inject TLA links
    for (var i = 0; i < groups.length; i++) {
      var g = groups[i];
      var cell = g.firstRow.querySelector('.col-tla');
      if (!cell) continue;

      var targetGroup = groups[nextGroupIdx[i]];
      var targetLineNo = getLineNo(targetGroup.firstRow);

      var targetId = anchorPrefix + 'l' + targetLineNo;

      var a = document.createElement('a');
      a.className = 'tla-link ' + CSS_CLASSES[g.type];
      a.textContent = LABELS[g.type];
      a.href = '#' + targetId;
      a.addEventListener('click', function(e) {
        var target = document.getElementById(this.getAttribute('href').substring(1));
        if (target) {
          e.preventDefault();
          // Scroll within the source-table-container
          var scrollBox = document.querySelector('.source-table-container');
          var row = target.closest('tr');
          if (scrollBox && row) {
            var thead = scrollBox.querySelector('thead');
            var theadHeight = thead ? thead.offsetHeight : 0;
            scrollBox.scrollTo({ top: row.offsetTop - theadHeight - 8, behavior: 'instant' });
          }
          history.replaceState(null, '', this.getAttribute('href'));
          // Highlight the target row (clear any previous highlight first)
          var prev = document.querySelector('.highlight-target');
          if (prev) prev.classList.remove('highlight-target');
          if (row) row.classList.add('highlight-target');
        }
      });
      cell.appendChild(a);
    }
  }

  // ===========================================
  // Line number click highlight
  // ===========================================

  function initLineHighlight() {
    var clickedFnItem = null;

    function highlightFromHash(scroll) {
      var prev = document.querySelector('.highlight-target');
      if (prev) prev.classList.remove('highlight-target');
      var prevFn = document.querySelector('.source-function-item.selected');
      if (prevFn) prevFn.classList.remove('selected');
      var id = window.location.hash.slice(1);
      if (!id) return;
      var el = document.getElementById(id);
      if (!el) return;
      var fnItem = clickedFnItem || document.querySelector('.source-function-item[href="#' + id + '"]');
      clickedFnItem = null;
      if (fnItem) fnItem.classList.add('selected');
      var row = el.closest('tr');
      if (row) {
        row.classList.add('highlight-target');
        if (scroll) {
          var scrollBox = document.querySelector('.source-table-container');
          if (scrollBox) {
            var thead = scrollBox.querySelector('thead');
            var theadHeight = thead ? thead.offsetHeight : 0;
            scrollBox.scrollTo({ top: row.offsetTop - theadHeight - 8, behavior: 'instant' });
          } else {
            row.scrollIntoView({ block: 'center' });
          }
        }
      }
    }

    // Handle clicks on function list items directly
    var fnList = document.querySelector('.source-functions-list');
    if (fnList) {
      fnList.addEventListener('click', function(e) {
        var item = e.target.closest('.source-function-item');
        if (!item) return;
        e.preventDefault();
        clickedFnItem = item;
        var href = item.getAttribute('href');
        if (href) history.replaceState(null, '', href);
        highlightFromHash(true);
      });
    }

    // Event delegation: single listener on the table container
    var container = document.querySelector('.source-table-container');
    if (container) {
      container.addEventListener('click', function(e) {
        var anchor = e.target.closest('.col-lineno a');
        if (!anchor) return;
        e.preventDefault();
        if (anchor.id) history.replaceState(null, '', '#' + anchor.id);
        highlightFromHash(false);
      });
    }

    // Highlight + scroll on initial load and back/forward navigation
    highlightFromHash(true);
    window.addEventListener('hashchange', function() { highlightFromHash(true); });
  }

  // ===========================================
  // Column Visibility Toggles
  // ===========================================

  function initColumnToggles() {
    var buttons = document.querySelectorAll('.col-toggle');
    if (buttons.length === 0) return;

    var table = document.querySelector('.source-table');
    if (!table) return;

    // Restore saved state
    var hidden = [];
    try {
      var saved = localStorage.getItem('gcovr-hidden-columns');
      if (saved) {
        hidden = JSON.parse(saved);
      } else {
        hidden = ['tla'];
      }
    } catch (e) {}

    // Apply saved hidden columns
    var fnList = document.querySelector('.source-functions-list');
    for (var i = 0; i < hidden.length; i++) {
      table.classList.add('hide-col-' + hidden[i]);
      if (fnList) {
        fnList.classList.add('hide-col-' + hidden[i]);
      }
    }

    // Update button appearance to match state
    buttons.forEach(function(btn) {
      var col = btn.getAttribute('data-col');
      if (hidden.indexOf(col) >= 0) {
        btn.classList.remove('show-col');
      }
    });

    // Handle clicks
    buttons.forEach(function(btn) {
      btn.addEventListener('click', function() {
        var col = this.getAttribute('data-col');
        var hideClass = 'hide-col-' + col;
        var isHidden = table.classList.toggle(hideClass);
        this.classList.toggle('show-col', !isHidden);

        // Sync with function list sidebar
        var fnList = document.querySelector('.source-functions-list');
        if (fnList) {
          fnList.classList.toggle(hideClass, isHidden);
        }

        // Save state
        var current = [];
        var allBtns = document.querySelectorAll('.col-toggle');
        allBtns.forEach(function(b) {
          if (!b.classList.contains('show-col')) {
            current.push(b.getAttribute('data-col'));
          }
        });
        localStorage.setItem('gcovr-hidden-columns', JSON.stringify(current));
      });
    });
  }

  // ===========================================
  // File nav keyboard shortcuts ([ and ])
  // ===========================================

  function initFileNavKeys() {
    var prevLink = document.querySelector('.source-nav-links .nav-prev') || document.querySelector('.nav-links .nav-prev');
    var nextLink = document.querySelector('.source-nav-links .nav-next') || document.querySelector('.nav-links .nav-next');
    if (!prevLink && !nextLink) return;

    document.addEventListener('keydown', function(e) {
      var tag = (e.target.tagName || '').toLowerCase();
      if (tag === 'input' || tag === 'textarea' || e.target.isContentEditable) return;
      // Re-query to pick up any DOM replacements by initNavOverride
      var prev = document.querySelector('.source-nav-links a.nav-prev') || document.querySelector('.nav-links a.nav-prev');
      var next = document.querySelector('.source-nav-links a.nav-next') || document.querySelector('.nav-links a.nav-next');
      if (e.key === '[' && prev) {
        window.location.href = prev.href;
      }
      if (e.key === ']' && next) {
        window.location.href = next.href;
      }
    });
  }

  // ===========================================
  // Enrich file nav tooltips with actual filenames
  // ===========================================

  function initFileNavTooltips() {
    if (!window.GCOVR_TREE_DATA) return;
    var links = document.querySelectorAll('.source-nav-links .nav-prev, .source-nav-links .nav-next, .nav-links .nav-prev, .nav-links .nav-next');
    for (var i = 0; i < links.length; i++) {
      var anchor = links[i];
      var href = anchor.getAttribute('href');
      if (!href || href === '#') continue;
      var filename = href.replace(/^.*\//, '').replace(/#.*$/, '');
      var node = findNodeInTree(window.GCOVR_TREE_DATA, filename);
      if (node && node.name) {
        var direction = anchor.classList.contains('nav-prev') ? 'Previous' : 'Next';
        anchor.title = direction + ': ' + node.name;
      }
    }
  }

  function findNodeInTree(nodes, targetLink) {
    for (var i = 0; i < nodes.length; i++) {
      var node = nodes[i];
      if (node.link === targetLink) return node;
      if (node.children) {
        var found = findNodeInTree(node.children, targetLink);
        if (found) return found;
      }
    }
    return null;
  }

  // ===========================================
  // Prefetch pages on hover for instant nav
  // ===========================================

  function initPrefetch() {
    // Skip for file:// protocol (fetch won't work)
    if (location.protocol === 'file:') return;

    var prefetched = {};

    document.addEventListener('mouseover', function(e) {
      var link = e.target.closest('a[href]');
      if (!link) return;

      var href = link.getAttribute('href');
      // Only prefetch local HTML pages
      if (!href || href.charAt(0) === '#' || href.indexOf('://') !== -1) return;
      if (prefetched[href]) return;

      prefetched[href] = true;
      var prefetchLink = document.createElement('link');
      prefetchLink.rel = 'prefetch';
      prefetchLink.href = href;
      document.head.appendChild(prefetchLink);
    });
  }

  function initFunctionListPersistence() {
    var details = document.querySelector('details.source-functions');
    if (!details) return;

    var key = 'gcovr-fn-list-open';
    if (sessionStorage.getItem(key) === 'true') {
      details.setAttribute('open', '');
    }

    details.addEventListener('toggle', function() {
      sessionStorage.setItem(key, details.open ? 'true' : 'false');
    });
  }

})();

window.GCOVR_TREE_DATA = [
  {
    "branchesClass": "coverage-medium",
    "branchesCoverage": "84.2",
    "children": [
      {
        "branchesClass": "coverage-medium",
        "branchesCoverage": "82.6",
        "children": [
          {
            "branchesClass": "coverage-medium",
            "branchesCoverage": "79.2",
            "children": [
              {
                "branchesClass": "coverage-medium",
                "branchesCoverage": "85.7",
                "coverage": "97.8",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "91.7",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "97.8",
                "linesExec": "45",
                "linesTotal": "46",
                "link": "index.buffer_param.hpp.9fa32aed3e21e3bfecc23c12e86aae8f.html",
                "name": "buffer_param.hpp"
              },
              {
                "branchesClass": "coverage-low",
                "branchesCoverage": "14.3",
                "coverage": "41.2",
                "coverageClass": "coverage-low",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-low",
                "functionsCoverage": "50.0",
                "isDirectory": false,
                "linesClass": "coverage-low",
                "linesCoverage": "41.2",
                "linesExec": "7",
                "linesTotal": "17",
                "link": "index.conditionally_enabled_event.hpp.55f4d7412fc066f1d6f24c8bb8092c9f.html",
                "name": "conditionally_enabled_event.hpp"
              },
              {
                "branchesClass": "coverage-high",
                "branchesCoverage": "90.0",
                "coverage": "100.0",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "100.0",
                "linesExec": "24",
                "linesTotal": "24",
                "link": "index.conditionally_enabled_mutex.hpp.b776cf8fd73bb99d1100558f3b9c1793.html",
                "name": "conditionally_enabled_mutex.hpp"
              },
              {
                "branchesClass": "coverage-high",
                "branchesCoverage": "100.0",
                "coverage": "100.0",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "100.0",
                "linesExec": "4",
                "linesTotal": "4",
                "link": "index.dispatch_coro.hpp.4c3fb81766654c945218f91ce0093c44.html",
                "name": "dispatch_coro.hpp"
              },
              {
                "branchesClass": "coverage-unknown",
                "branchesCoverage": "-",
                "coverage": "100.0",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "100.0",
                "linesExec": "2",
                "linesTotal": "2",
                "link": "index.file_service.hpp.47ae5e985fb8c0a30fff3728a684b62b.html",
                "name": "file_service.hpp"
              },
              {
                "branchesClass": "coverage-medium",
                "branchesCoverage": "81.3",
                "coverage": "100.0",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-medium",
                "functionsCoverage": "89.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "100.0",
                "linesExec": "103",
                "linesTotal": "103",
                "link": "index.intrusive.hpp.0d94121c15ba2d09ffd0f0ee4dca2d9f.html",
                "name": "intrusive.hpp"
              },
              {
                "branchesClass": "coverage-unknown",
                "branchesCoverage": "-",
                "coverage": "100.0",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "100.0",
                "linesExec": "2",
                "linesTotal": "2",
                "link": "index.local_stream_acceptor_service.hpp.812c04884a1f02717400b788ec43de21.html",
                "name": "local_stream_acceptor_service.hpp"
              },
              {
                "branchesClass": "coverage-unknown",
                "branchesCoverage": "-",
                "coverage": "100.0",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "100.0",
                "linesExec": "2",
                "linesTotal": "2",
                "link": "index.local_stream_service.hpp.16f38ba4fbf00536f0f049352733de0f.html",
                "name": "local_stream_service.hpp"
              },
              {
                "branchesClass": "coverage-medium",
                "branchesCoverage": "78.6",
                "coverage": "94.2",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "98.7",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "94.2",
                "linesExec": "65",
                "linesTotal": "69",
                "link": "index.object_pool.hpp.bcec6100a77c649aa82e08103e43e07b.html",
                "name": "object_pool.hpp"
              },
              {
                "branchesClass": "coverage-medium",
                "branchesCoverage": "81.2",
                "coverage": "100.0",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "100.0",
                "linesExec": "44",
                "linesTotal": "44",
                "link": "index.object_ref.hpp.578070bf804d5d7ddad8ef55b5bbaecb.html",
                "name": "object_ref.hpp"
              },
              {
                "branchesClass": "coverage-high",
                "branchesCoverage": "100.0",
                "coverage": "89.0",
                "coverageClass": "coverage-medium",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "95.4",
                "isDirectory": false,
                "linesClass": "coverage-medium",
                "linesCoverage": "89.0",
                "linesExec": "73",
                "linesTotal": "82",
                "link": "index.op_base.hpp.f042724d40333548952498755131c326.html",
                "name": "op_base.hpp"
              },
              {
                "branchesClass": "coverage-high",
                "branchesCoverage": "100.0",
                "coverage": "100.0",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "100.0",
                "linesExec": "8",
                "linesTotal": "8",
                "link": "index.op_kind.hpp.bec95c663f80bfcfccc473ef287469c4.html",
                "name": "op_kind.hpp"
              },
              {
                "branchesClass": "coverage-unknown",
                "branchesCoverage": "-",
                "coverage": "100.0",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "100.0",
                "linesExec": "2",
                "linesTotal": "2",
                "link": "index.random_access_file_service.hpp.f2ff4f1a74012ae66ab4d71eed596489.html",
                "name": "random_access_file_service.hpp"
              },
              {
                "branchesClass": "coverage-low",
                "branchesCoverage": "50.0",
                "coverage": "91.4",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "91.7",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "91.4",
                "linesExec": "32",
                "linesTotal": "35",
                "link": "index.scheduler.hpp.b9966f659c05883b76a3929d20ab6946.html",
                "name": "scheduler.hpp"
              },
              {
                "branchesClass": "coverage-low",
                "branchesCoverage": "7.1",
                "coverage": "63.2",
                "coverageClass": "coverage-low",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-low",
                "functionsCoverage": "57.1",
                "isDirectory": false,
                "linesClass": "coverage-low",
                "linesCoverage": "63.2",
                "linesExec": "12",
                "linesTotal": "19",
                "link": "index.scheduler_op.hpp.c938ee577fc126a3da9a3dd52e9e2976.html",
                "name": "scheduler_op.hpp"
              },
              {
                "branchesClass": "coverage-medium",
                "branchesCoverage": "87.8",
                "coverage": "89.9",
                "coverageClass": "coverage-medium",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-medium",
                "linesCoverage": "89.9",
                "linesExec": "71",
                "linesTotal": "79",
                "link": "index.thread_pool.hpp.beedc9dd13eb4a6a3f689694b0af3128.html",
                "name": "thread_pool.hpp"
              },
              {
                "branchesClass": "coverage-medium",
                "branchesCoverage": "82.6",
                "coverage": "100.0",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-medium",
                "functionsCoverage": "87.2",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "100.0",
                "linesExec": "68",
                "linesTotal": "68",
                "link": "index.timeout_awaitable.hpp.472ccdabfb9426099457df31e0b97ce7.html",
                "name": "timeout_awaitable.hpp"
              },
              {
                "branchesClass": "coverage-high",
                "branchesCoverage": "100.0",
                "coverage": "95.5",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-medium",
                "functionsCoverage": "88.9",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "95.5",
                "linesExec": "21",
                "linesTotal": "22",
                "link": "index.timeout_coro.hpp.b05637c1db0b9b0b780c21dfc21ea45c.html",
                "name": "timeout_coro.hpp"
              },
              {
                "branchesClass": "coverage-medium",
                "branchesCoverage": "83.3",
                "coverage": "94.7",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "90.9",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "94.7",
                "linesExec": "72",
                "linesTotal": "76",
                "link": "index.timer.hpp.85f3d0fef79b7f2f18353ddf411180b4.html",
                "name": "timer.hpp"
              },
              {
                "branchesClass": "coverage-medium",
                "branchesCoverage": "78.7",
                "coverage": "92.1",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "92.1",
                "linesExec": "232",
                "linesTotal": "252",
                "link": "index.timer_service.hpp.af4aa31cf5e98ef232ef52d5fc328571.html",
                "name": "timer_service.hpp"
              },
              {
                "branchesClass": "coverage-unknown",
                "branchesCoverage": "-",
                "coverage": "100.0",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "100.0",
                "linesExec": "2",
                "linesTotal": "2",
                "link": "index.udp_service.hpp.63440a7afd185263fb3ecbdc537ed56d.html",
                "name": "udp_service.hpp"
              },
              {
                "branchesClass": "coverage-unknown",
                "branchesCoverage": "-",
                "coverage": "100.0",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "100.0",
                "linesExec": "6",
                "linesTotal": "6",
                "link": "index.win_handle_service.hpp.48f3650589ebc04866de0cef10b0b654.html",
                "name": "win_handle_service.hpp"
              }
            ],
            "coverage": "93.0",
            "coverageClass": "coverage-high",
            "diff": "UNDEFINED",
            "functionsClass": "coverage-high",
            "functionsCoverage": "93.0",
            "isDirectory": true,
            "linesClass": "coverage-high",
            "linesCoverage": "93.0",
            "linesExec": "897",
            "linesTotal": "964",
            "link": "index.detail.28b3a5c34bfd9f2f42154012b6bbd57e.html",
            "name": "detail"
          },
          {
            "branchesClass": "coverage-medium",
            "branchesCoverage": "83.3",
            "children": [
              {
                "branchesClass": "coverage-medium",
                "branchesCoverage": "75.0",
                "coverage": "100.0",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "100.0",
                "linesExec": "54",
                "linesTotal": "54",
                "link": "index.io_object.hpp.c58fc563108a3d642a733957d9d108e2.html",
                "name": "io_object.hpp"
              },
              {
                "branchesClass": "coverage-high",
                "branchesCoverage": "100.0",
                "coverage": "100.0",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-medium",
                "functionsCoverage": "81.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "100.0",
                "linesExec": "13",
                "linesTotal": "13",
                "link": "index.io_read_stream.hpp.208110520eae57000c27624fb80fcb02.html",
                "name": "io_read_stream.hpp"
              },
              {
                "branchesClass": "coverage-high",
                "branchesCoverage": "100.0",
                "coverage": "100.0",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "100.0",
                "linesExec": "15",
                "linesTotal": "15",
                "link": "index.io_signal_set.hpp.c7acb622dca278d47fd929b4ac681938.html",
                "name": "io_signal_set.hpp"
              },
              {
                "branchesClass": "coverage-high",
                "branchesCoverage": "100.0",
                "coverage": "100.0",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "100.0",
                "linesExec": "7",
                "linesTotal": "7",
                "link": "index.io_stream.hpp.84de4cdd9b081d259c7a0ace80a4c19f.html",
                "name": "io_stream.hpp"
              },
              {
                "branchesClass": "coverage-high",
                "branchesCoverage": "100.0",
                "coverage": "100.0",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "100.0",
                "linesExec": "13",
                "linesTotal": "13",
                "link": "index.io_write_stream.hpp.08e88398e19315293bc38438092e853c.html",
                "name": "io_write_stream.hpp"
              }
            ],
            "coverage": "100.0",
            "coverageClass": "coverage-high",
            "diff": "UNDEFINED",
            "functionsClass": "coverage-high",
            "functionsCoverage": "94.9",
            "isDirectory": true,
            "linesClass": "coverage-high",
            "linesCoverage": "100.0",
            "linesExec": "102",
            "linesTotal": "102",
            "link": "index.io.29e11ccd645cee93dd7043af37bfcf15.html",
            "name": "io"
          },
          {
            "branchesClass": "coverage-medium",
            "branchesCoverage": "81.8",
            "children": [
              {
                "branchesClass": "coverage-medium",
                "branchesCoverage": "81.0",
                "children": [
                  {
                    "branchesClass": "coverage-medium",
                    "branchesCoverage": "81.0",
                    "children": [
                      {
                        "branchesClass": "coverage-low",
                        "branchesCoverage": "70.0",
                        "coverage": "96.1",
                        "coverageClass": "coverage-high",
                        "diff": "UNDEFINED",
                        "functionsClass": "coverage-high",
                        "functionsCoverage": "100.0",
                        "isDirectory": false,
                        "linesClass": "coverage-high",
                        "linesCoverage": "96.1",
                        "linesExec": "124",
                        "linesTotal": "129",
                        "link": "index.win_afd.hpp.0abf504c5a698062dd0c5c9fac50f976.html",
                        "name": "win_afd.hpp"
                      },
                      {
                        "branchesClass": "coverage-high",
                        "branchesCoverage": "93.5",
                        "coverage": "97.9",
                        "coverageClass": "coverage-high",
                        "diff": "UNDEFINED",
                        "functionsClass": "coverage-high",
                        "functionsCoverage": "100.0",
                        "isDirectory": false,
                        "linesClass": "coverage-high",
                        "linesCoverage": "97.9",
                        "linesExec": "186",
                        "linesTotal": "190",
                        "link": "index.win_afd_poller.hpp.388f2f0eb2a9d3d46a7bbd25604cd5c9.html",
                        "name": "win_afd_poller.hpp"
                      },
                      {
                        "branchesClass": "coverage-medium",
                        "branchesCoverage": "87.5",
                        "coverage": "100.0",
                        "coverageClass": "coverage-high",
                        "diff": "UNDEFINED",
                        "functionsClass": "coverage-high",
                        "functionsCoverage": "100.0",
                        "isDirectory": false,
                        "linesClass": "coverage-high",
                        "linesCoverage": "100.0",
                        "linesExec": "13",
                        "linesTotal": "13",
                        "link": "index.win_dissociate.hpp.6150011e3d60bd8b669eab6bb402076e.html",
                        "name": "win_dissociate.hpp"
                      },
                      {
                        "branchesClass": "coverage-high",
                        "branchesCoverage": "92.3",
                        "coverage": "98.1",
                        "coverageClass": "coverage-high",
                        "diff": "UNDEFINED",
                        "functionsClass": "coverage-high",
                        "functionsCoverage": "100.0",
                        "isDirectory": false,
                        "linesClass": "coverage-high",
                        "linesCoverage": "98.1",
                        "linesExec": "153",
                        "linesTotal": "156",
                        "link": "index.win_file_service.hpp.ab753b1d8fb9fbe0a4d0a4348729e87b.html",
                        "name": "win_file_service.hpp"
                      },
                      {
                        "branchesClass": "coverage-unknown",
                        "branchesCoverage": "-",
                        "coverage": "100.0",
                        "coverageClass": "coverage-high",
                        "diff": "UNDEFINED",
                        "functionsClass": "coverage-high",
                        "functionsCoverage": "100.0",
                        "isDirectory": false,
                        "linesClass": "coverage-high",
                        "linesCoverage": "100.0",
                        "linesExec": "2",
                        "linesTotal": "2",
                        "link": "index.win_local_stream_acceptor.hpp.66dca29ab60853436a93e7ba351c844d.html",
                        "name": "win_local_stream_acceptor.hpp"
                      },
                      {
                        "branchesClass": "coverage-low",
                        "branchesCoverage": "74.0",
                        "coverage": "98.1",
                        "coverageClass": "coverage-high",
                        "diff": "UNDEFINED",
                        "functionsClass": "coverage-high",
                        "functionsCoverage": "100.0",
                        "isDirectory": false,
                        "linesClass": "coverage-high",
                        "linesCoverage": "98.1",
                        "linesExec": "203",
                        "linesTotal": "207",
                        "link": "index.win_local_stream_acceptor_service.hpp.db4f5b2ed9aae45c68fd0afb5dffd309.html",
                        "name": "win_local_stream_acceptor_service.hpp"
                      },
                      {
                        "branchesClass": "coverage-medium",
                        "branchesCoverage": "78.3",
                        "coverage": "96.0",
                        "coverageClass": "coverage-high",
                        "diff": "UNDEFINED",
                        "functionsClass": "coverage-high",
                        "functionsCoverage": "98.0",
                        "isDirectory": false,
                        "linesClass": "coverage-high",
                        "linesCoverage": "96.0",
                        "linesExec": "431",
                        "linesTotal": "449",
                        "link": "index.win_local_stream_service.hpp.cb6c123bc0ee79f9ecbca932a260b98e.html",
                        "name": "win_local_stream_service.hpp"
                      },
                      {
                        "branchesClass": "coverage-unknown",
                        "branchesCoverage": "-",
                        "coverage": "100.0",
                        "coverageClass": "coverage-high",
                        "diff": "UNDEFINED",
                        "functionsClass": "coverage-high",
                        "functionsCoverage": "100.0",
                        "isDirectory": false,
                        "linesClass": "coverage-high",
                        "linesCoverage": "100.0",
                        "linesExec": "2",
                        "linesTotal": "2",
                        "link": "index.win_local_stream_socket.hpp.4b77cfc15027dcf8d3e135fe676a7c1c.html",
                        "name": "win_local_stream_socket.hpp"
                      },
                      {
                        "branchesClass": "coverage-high",
                        "branchesCoverage": "100.0",
                        "coverage": "100.0",
                        "coverageClass": "coverage-high",
                        "diff": "UNDEFINED",
                        "functionsClass": "coverage-high",
                        "functionsCoverage": "100.0",
                        "isDirectory": false,
                        "linesClass": "coverage-high",
                        "linesCoverage": "100.0",
                        "linesExec": "12",
                        "linesTotal": "12",
                        "link": "index.win_mutex.hpp.00ad790b3f68fbf6e3aad30fb827174f.html",
                        "name": "win_mutex.hpp"
                      },
                      {
                        "branchesClass": "coverage-low",
                        "branchesCoverage": "64.3",
                        "coverage": "89.4",
                        "coverageClass": "coverage-medium",
                        "diff": "UNDEFINED",
                        "functionsClass": "coverage-high",
                        "functionsCoverage": "90.6",
                        "isDirectory": false,
                        "linesClass": "coverage-medium",
                        "linesCoverage": "89.4",
                        "linesExec": "160",
                        "linesTotal": "179",
                        "link": "index.win_object_handle_service.hpp.704aedcb0069dabe454defe89f725eeb.html",
                        "name": "win_object_handle_service.hpp"
                      },
                      {
                        "branchesClass": "coverage-unknown",
                        "branchesCoverage": "-",
                        "coverage": "100.0",
                        "coverageClass": "coverage-high",
                        "diff": "UNDEFINED",
                        "functionsClass": "coverage-high",
                        "functionsCoverage": "100.0",
                        "isDirectory": false,
                        "linesClass": "coverage-high",
                        "linesCoverage": "100.0",
                        "linesExec": "8",
                        "linesTotal": "8",
                        "link": "index.win_open_file.hpp.bfc15b32b9476ca91f4e277477d344f9.html",
                        "name": "win_open_file.hpp"
                      },
                      {
                        "branchesClass": "coverage-medium",
                        "branchesCoverage": "88.2",
                        "coverage": "99.3",
                        "coverageClass": "coverage-high",
                        "diff": "UNDEFINED",
                        "functionsClass": "coverage-high",
                        "functionsCoverage": "100.0",
                        "isDirectory": false,
                        "linesClass": "coverage-high",
                        "linesCoverage": "99.3",
                        "linesExec": "268",
                        "linesTotal": "270",
                        "link": "index.win_overlapped_handle.hpp.f165ccdaa32a54685c9fa78df1efaae5.html",
                        "name": "win_overlapped_handle.hpp"
                      },
                      {
                        "branchesClass": "coverage-high",
                        "branchesCoverage": "90.0",
                        "coverage": "100.0",
                        "coverageClass": "coverage-high",
                        "diff": "UNDEFINED",
                        "functionsClass": "coverage-high",
                        "functionsCoverage": "100.0",
                        "isDirectory": false,
                        "linesClass": "coverage-high",
                        "linesCoverage": "100.0",
                        "linesExec": "69",
                        "linesTotal": "69",
                        "link": "index.win_overlapped_op.hpp.8b7bcf70482e2a3cace797fd0973cf45.html",
                        "name": "win_overlapped_op.hpp"
                      },
                      {
                        "branchesClass": "coverage-unknown",
                        "branchesCoverage": "-",
                        "coverage": "100.0",
                        "coverageClass": "coverage-high",
                        "diff": "UNDEFINED",
                        "functionsClass": "coverage-high",
                        "functionsCoverage": "100.0",
                        "isDirectory": false,
                        "linesClass": "coverage-high",
                        "linesCoverage": "100.0",
                        "linesExec": "4",
                        "linesTotal": "4",
                        "link": "index.win_random_access_file.hpp.1543a363d195396127f584133f8fa57e.html",
                        "name": "win_random_access_file.hpp"
                      },
                      {
                        "branchesClass": "coverage-high",
                        "branchesCoverage": "90.6",
                        "coverage": "96.8",
                        "coverageClass": "coverage-high",
                        "diff": "UNDEFINED",
                        "functionsClass": "coverage-high",
                        "functionsCoverage": "96.3",
                        "isDirectory": false,
                        "linesClass": "coverage-high",
                        "linesCoverage": "96.8",
                        "linesExec": "121",
                        "linesTotal": "125",
                        "link": "index.win_random_access_file_service.hpp.d21d7d2251008e564979a3d0de096bda.html",
                        "name": "win_random_access_file_service.hpp"
                      },
                      {
                        "branchesClass": "coverage-low",
                        "branchesCoverage": "62.5",
                        "coverage": "91.5",
                        "coverageClass": "coverage-high",
                        "diff": "UNDEFINED",
                        "functionsClass": "coverage-high",
                        "functionsCoverage": "93.8",
                        "isDirectory": false,
                        "linesClass": "coverage-high",
                        "linesCoverage": "91.5",
                        "linesExec": "43",
                        "linesTotal": "47",
                        "link": "index.win_random_access_handle_service.hpp.d3efca06675f44b6212dfffd27b84ec8.html",
                        "name": "win_random_access_handle_service.hpp"
                      },
                      {
                        "branchesClass": "coverage-low",
                        "branchesCoverage": "12.5",
                        "coverage": "50.0",
                        "coverageClass": "coverage-low",
                        "diff": "UNDEFINED",
                        "functionsClass": "coverage-low",
                        "functionsCoverage": "66.7",
                        "isDirectory": false,
                        "linesClass": "coverage-low",
                        "linesCoverage": "50.0",
                        "linesExec": "7",
                        "linesTotal": "14",
                        "link": "index.win_resolver.hpp.61f848746eef5c211c6372b95db8a037.html",
                        "name": "win_resolver.hpp"
                      },
                      {
                        "branchesClass": "coverage-medium",
                        "branchesCoverage": "86.6",
                        "coverage": "94.1",
                        "coverageClass": "coverage-high",
                        "diff": "UNDEFINED",
                        "functionsClass": "coverage-high",
                        "functionsCoverage": "96.8",
                        "isDirectory": false,
                        "linesClass": "coverage-high",
                        "linesCoverage": "94.1",
                        "linesExec": "270",
                        "linesTotal": "287",
                        "link": "index.win_resolver_service.hpp.ae39e06600c6fcb58ee370584b5dcf6c.html",
                        "name": "win_resolver_service.hpp"
                      },
                      {
                        "branchesClass": "coverage-medium",
                        "branchesCoverage": "75.1",
                        "coverage": "95.0",
                        "coverageClass": "coverage-high",
                        "diff": "UNDEFINED",
                        "functionsClass": "coverage-high",
                        "functionsCoverage": "100.0",
                        "isDirectory": false,
                        "linesClass": "coverage-high",
                        "linesCoverage": "95.0",
                        "linesExec": "420",
                        "linesTotal": "442",
                        "link": "index.win_scheduler.hpp.75af0b294a4ef590922c30dd3d5c2951.html",
                        "name": "win_scheduler.hpp"
                      },
                      {
                        "branchesClass": "coverage-low",
                        "branchesCoverage": "50.0",
                        "coverage": "100.0",
                        "coverageClass": "coverage-high",
                        "diff": "UNDEFINED",
                        "functionsClass": "coverage-high",
                        "functionsCoverage": "100.0",
                        "isDirectory": false,
                        "linesClass": "coverage-high",
                        "linesCoverage": "100.0",
                        "linesExec": "18",
                        "linesTotal": "18",
                        "link": "index.win_signal.hpp.07b7bb67d45c43db8acf146f223b3e91.html",
                        "name": "win_signal.hpp"
                      },
                      {
                        "branchesClass": "coverage-medium",
                        "branchesCoverage": "87.2",
                        "coverage": "100.0",
                        "coverageClass": "coverage-high",
                        "diff": "UNDEFINED",
                        "functionsClass": "coverage-high",
                        "functionsCoverage": "100.0",
                        "isDirectory": false,
                        "linesClass": "coverage-high",
                        "linesCoverage": "100.0",
                        "linesExec": "346",
                        "linesTotal": "346",
                        "link": "index.win_signals.hpp.32a887be588f0ec9959ab1f6f0c4d43c.html",
                        "name": "win_signals.hpp"
                      },
                      {
                        "branchesClass": "coverage-unknown",
                        "branchesCoverage": "-",
                        "coverage": "100.0",
                        "coverageClass": "coverage-high",
                        "diff": "UNDEFINED",
                        "functionsClass": "coverage-high",
                        "functionsCoverage": "100.0",
                        "isDirectory": false,
                        "linesClass": "coverage-high",
                        "linesCoverage": "100.0",
                        "linesExec": "4",
                        "linesTotal": "4",
                        "link": "index.win_stream_file.hpp.a4e7dda191ad393cca463dae6a2011de.html",
                        "name": "win_stream_file.hpp"
                      },
                      {
                        "branchesClass": "coverage-medium",
                        "branchesCoverage": "75.0",
                        "coverage": "97.8",
                        "coverageClass": "coverage-high",
                        "diff": "UNDEFINED",
                        "functionsClass": "coverage-high",
                        "functionsCoverage": "100.0",
                        "isDirectory": false,
                        "linesClass": "coverage-high",
                        "linesCoverage": "97.8",
                        "linesExec": "45",
                        "linesTotal": "46",
                        "link": "index.win_stream_handle_service.hpp.bcbf631b362c64037fbc84304ba2fb75.html",
                        "name": "win_stream_handle_service.hpp"
                      },
                      {
                        "branchesClass": "coverage-unknown",
                        "branchesCoverage": "-",
                        "coverage": "100.0",
                        "coverageClass": "coverage-high",
                        "diff": "UNDEFINED",
                        "functionsClass": "coverage-high",
                        "functionsCoverage": "100.0",
                        "isDirectory": false,
                        "linesClass": "coverage-high",
                        "linesCoverage": "100.0",
                        "linesExec": "2",
                        "linesTotal": "2",
                        "link": "index.win_tcp_acceptor.hpp.c5409819d2f98ebfc134b448e293cf5c.html",
                        "name": "win_tcp_acceptor.hpp"
                      },
                      {
                        "branchesClass": "coverage-medium",
                        "branchesCoverage": "80.4",
                        "coverage": "99.6",
                        "coverageClass": "coverage-high",
                        "diff": "UNDEFINED",
                        "functionsClass": "coverage-high",
                        "functionsCoverage": "100.0",
                        "isDirectory": false,
                        "linesClass": "coverage-high",
                        "linesCoverage": "99.6",
                        "linesExec": "222",
                        "linesTotal": "223",
                        "link": "index.win_tcp_acceptor_service.hpp.b1fb98479a758ce52fc8abe9024e6e23.html",
                        "name": "win_tcp_acceptor_service.hpp"
                      },
                      {
                        "branchesClass": "coverage-medium",
                        "branchesCoverage": "84.2",
                        "coverage": "98.4",
                        "coverageClass": "coverage-high",
                        "diff": "UNDEFINED",
                        "functionsClass": "coverage-high",
                        "functionsCoverage": "100.0",
                        "isDirectory": false,
                        "linesClass": "coverage-high",
                        "linesCoverage": "98.4",
                        "linesExec": "491",
                        "linesTotal": "499",
                        "link": "index.win_tcp_service.hpp.7e3c7faaf3849422697cb2fc5d3bf5a2.html",
                        "name": "win_tcp_service.hpp"
                      },
                      {
                        "branchesClass": "coverage-unknown",
                        "branchesCoverage": "-",
                        "coverage": "100.0",
                        "coverageClass": "coverage-high",
                        "diff": "UNDEFINED",
                        "functionsClass": "coverage-high",
                        "functionsCoverage": "100.0",
                        "isDirectory": false,
                        "linesClass": "coverage-high",
                        "linesCoverage": "100.0",
                        "linesExec": "2",
                        "linesTotal": "2",
                        "link": "index.win_tcp_socket.hpp.b527c5041ae8d523188cfba39dbf276c.html",
                        "name": "win_tcp_socket.hpp"
                      },
                      {
                        "branchesClass": "coverage-high",
                        "branchesCoverage": "100.0",
                        "coverage": "100.0",
                        "coverageClass": "coverage-high",
                        "diff": "UNDEFINED",
                        "functionsClass": "coverage-high",
                        "functionsCoverage": "100.0",
                        "isDirectory": false,
                        "linesClass": "coverage-high",
                        "linesCoverage": "100.0",
                        "linesExec": "6",
                        "linesTotal": "6",
                        "link": "index.win_timers.hpp.fc22f529f76dc8e025d2edea8a5c03ea.html",
                        "name": "win_timers.hpp"
                      },
                      {
                        "branchesClass": "coverage-medium",
                        "branchesCoverage": "85.3",
                        "coverage": "83.9",
                        "coverageClass": "coverage-medium",
                        "diff": "UNDEFINED",
                        "functionsClass": "coverage-high",
                        "functionsCoverage": "100.0",
                        "isDirectory": false,
                        "linesClass": "coverage-medium",
                        "linesCoverage": "83.9",
                        "linesExec": "47",
                        "linesTotal": "56",
                        "link": "index.win_timers_thread.hpp.58c52f8b37eb250996be7fe942f74cc0.html",
                        "name": "win_timers_thread.hpp"
                      },
                      {
                        "branchesClass": "coverage-medium",
                        "branchesCoverage": "75.7",
                        "coverage": "92.1",
                        "coverageClass": "coverage-high",
                        "diff": "UNDEFINED",
                        "functionsClass": "coverage-high",
                        "functionsCoverage": "91.5",
                        "isDirectory": false,
                        "linesClass": "coverage-high",
                        "linesCoverage": "92.1",
                        "linesExec": "443",
                        "linesTotal": "481",
                        "link": "index.win_udp_service.hpp.211edbb247d3d5b3502cfc86f210862b.html",
                        "name": "win_udp_service.hpp"
                      },
                      {
                        "branchesClass": "coverage-unknown",
                        "branchesCoverage": "-",
                        "coverage": "100.0",
                        "coverageClass": "coverage-high",
                        "diff": "UNDEFINED",
                        "functionsClass": "coverage-high",
                        "functionsCoverage": "100.0",
                        "isDirectory": false,
                        "linesClass": "coverage-high",
                        "linesCoverage": "100.0",
                        "linesExec": "2",
                        "linesTotal": "2",
                        "link": "index.win_udp_socket.hpp.e88c9320733eb939e838853c8ca9fdb3.html",
                        "name": "win_udp_socket.hpp"
                      },
                      {
                        "branchesClass": "coverage-medium",
                        "branchesCoverage": "85.2",
                        "coverage": "92.2",
                        "coverageClass": "coverage-high",
                        "diff": "UNDEFINED",
                        "functionsClass": "coverage-high",
                        "functionsCoverage": "100.0",
                        "isDirectory": false,
                        "linesClass": "coverage-high",
                        "linesCoverage": "92.2",
                        "linesExec": "83",
                        "linesTotal": "90",
                        "link": "index.win_validate_handle.hpp.2af1253c163b59e9ef1d0787e483015e.html",
                        "name": "win_validate_handle.hpp"
                      },
                      {
                        "branchesClass": "coverage-high",
                        "branchesCoverage": "90.0",
                        "coverage": "100.0",
                        "coverageClass": "coverage-high",
                        "diff": "UNDEFINED",
                        "functionsClass": "coverage-high",
                        "functionsCoverage": "100.0",
                        "isDirectory": false,
                        "linesClass": "coverage-high",
                        "linesCoverage": "100.0",
                        "linesExec": "12",
                        "linesTotal": "12",
                        "link": "index.win_wsa_init.hpp.a63821691aaeba05d8abfbe948dcda8d.html",
                        "name": "win_wsa_init.hpp"
                      }
                    ],
                    "coverage": "96.1",
                    "coverageClass": "coverage-high",
                    "diff": "UNDEFINED",
                    "functionsClass": "coverage-high",
                    "functionsCoverage": "97.8",
                    "isDirectory": true,
                    "linesClass": "coverage-high",
                    "linesCoverage": "96.1",
                    "linesExec": "4219",
                    "linesTotal": "4392",
                    "link": "index.iocp.09647c86ee3e7534ef6fb6f1d018998c.html",
                    "name": "iocp"
                  },
                  {
                    "branchesClass": "coverage-medium",
                    "branchesCoverage": "83.3",
                    "children": [
                      {
                        "branchesClass": "coverage-medium",
                        "branchesCoverage": "83.3",
                        "coverage": "100.0",
                        "coverageClass": "coverage-high",
                        "diff": "UNDEFINED",
                        "functionsClass": "coverage-high",
                        "functionsCoverage": "100.0",
                        "isDirectory": false,
                        "linesClass": "coverage-high",
                        "linesCoverage": "100.0",
                        "linesExec": "16",
                        "linesTotal": "16",
                        "link": "index.reactor_defer_policy.hpp.cf39ca99cc4d89c72416995150117446.html",
                        "name": "reactor_defer_policy.hpp"
                      }
                    ],
                    "coverage": "100.0",
                    "coverageClass": "coverage-high",
                    "diff": "UNDEFINED",
                    "functionsClass": "coverage-high",
                    "functionsCoverage": "100.0",
                    "isDirectory": true,
                    "linesClass": "coverage-high",
                    "linesCoverage": "100.0",
                    "linesExec": "16",
                    "linesTotal": "16",
                    "link": "index.reactor.33adc1d2c1b889d4d21e5ac1e1a724c3.html",
                    "name": "reactor"
                  },
                  {
                    "branchesClass": "coverage-medium",
                    "branchesCoverage": "75.0",
                    "coverage": "81.8",
                    "coverageClass": "coverage-medium",
                    "diff": "UNDEFINED",
                    "functionsClass": "coverage-medium",
                    "functionsCoverage": "83.3",
                    "isDirectory": false,
                    "linesClass": "coverage-medium",
                    "linesCoverage": "81.8",
                    "linesExec": "18",
                    "linesTotal": "22",
                    "link": "index.coro_op.hpp.2dd99468f066e3a6afa57778fcd512b0.html",
                    "name": "coro_op.hpp"
                  },
                  {
                    "branchesClass": "coverage-high",
                    "branchesCoverage": "92.9",
                    "coverage": "92.9",
                    "coverageClass": "coverage-high",
                    "diff": "UNDEFINED",
                    "functionsClass": "coverage-high",
                    "functionsCoverage": "100.0",
                    "isDirectory": false,
                    "linesClass": "coverage-high",
                    "linesCoverage": "92.9",
                    "linesExec": "13",
                    "linesTotal": "14",
                    "link": "index.coro_op_complete.hpp.f87ba72e71ab3183c7395145fb330150.html",
                    "name": "coro_op_complete.hpp"
                  },
                  {
                    "branchesClass": "coverage-low",
                    "branchesCoverage": "72.5",
                    "coverage": "91.9",
                    "coverageClass": "coverage-high",
                    "diff": "UNDEFINED",
                    "functionsClass": "coverage-high",
                    "functionsCoverage": "100.0",
                    "isDirectory": false,
                    "linesClass": "coverage-high",
                    "linesCoverage": "91.9",
                    "linesExec": "91",
                    "linesTotal": "99",
                    "link": "index.endpoint_convert.hpp.4418b6b0778633ab97da1a9f24ce0f40.html",
                    "name": "endpoint_convert.hpp"
                  },
                  {
                    "branchesClass": "coverage-medium",
                    "branchesCoverage": "87.5",
                    "coverage": "91.7",
                    "coverageClass": "coverage-high",
                    "diff": "UNDEFINED",
                    "functionsClass": "coverage-high",
                    "functionsCoverage": "100.0",
                    "isDirectory": false,
                    "linesClass": "coverage-high",
                    "linesCoverage": "91.7",
                    "linesExec": "22",
                    "linesTotal": "24",
                    "link": "index.make_err.hpp.3fac0e81cde01ef22bfa6dc7e737aaf6.html",
                    "name": "make_err.hpp"
                  },
                  {
                    "branchesClass": "coverage-low",
                    "branchesCoverage": "66.7",
                    "coverage": "77.8",
                    "coverageClass": "coverage-medium",
                    "diff": "UNDEFINED",
                    "functionsClass": "coverage-high",
                    "functionsCoverage": "100.0",
                    "isDirectory": false,
                    "linesClass": "coverage-medium",
                    "linesCoverage": "77.8",
                    "linesExec": "7",
                    "linesTotal": "9",
                    "link": "index.msg_flags.hpp.19b05e398a1d8e278de25a1acad49980.html",
                    "name": "msg_flags.hpp"
                  }
                ],
                "coverage": "95.8",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "97.7",
                "isDirectory": true,
                "linesClass": "coverage-high",
                "linesCoverage": "95.8",
                "linesExec": "4386",
                "linesTotal": "4576",
                "link": "index.detail.e9addf03bc19b769521ca765dd3e1168.html",
                "name": "detail"
              },
              {
                "branchesClass": "coverage-high",
                "branchesCoverage": "96.4",
                "coverage": "100.0",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "100.0",
                "linesExec": "58",
                "linesTotal": "58",
                "link": "index.native_io_context.hpp.2902a62851a0168a12e9dd2b77d8ed76.html",
                "name": "native_io_context.hpp"
              },
              {
                "branchesClass": "coverage-high",
                "branchesCoverage": "95.8",
                "coverage": "95.7",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "95.7",
                "linesExec": "67",
                "linesTotal": "70",
                "link": "index.native_local_stream_acceptor.hpp.ac0299282dbd31209b4fabfe4c6039ff.html",
                "name": "native_local_stream_acceptor.hpp"
              },
              {
                "branchesClass": "coverage-medium",
                "branchesCoverage": "87.5",
                "coverage": "100.0",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "100.0",
                "linesExec": "59",
                "linesTotal": "59",
                "link": "index.native_local_stream_socket.hpp.f347771aa0a6816d25c0a56897006d70.html",
                "name": "native_local_stream_socket.hpp"
              },
              {
                "branchesClass": "coverage-high",
                "branchesCoverage": "100.0",
                "coverage": "100.0",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "100.0",
                "linesExec": "27",
                "linesTotal": "27",
                "link": "index.native_random_access_file.hpp.6156301cfc23415fb6fcd447d2818908.html",
                "name": "native_random_access_file.hpp"
              },
              {
                "branchesClass": "coverage-high",
                "branchesCoverage": "90.5",
                "coverage": "96.3",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "96.3",
                "linesExec": "52",
                "linesTotal": "54",
                "link": "index.native_resolver.hpp.234718d9018f6559f6d3da7fd0330e43.html",
                "name": "native_resolver.hpp"
              },
              {
                "branchesClass": "coverage-unknown",
                "branchesCoverage": "-",
                "coverage": "100.0",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "100.0",
                "linesExec": "10",
                "linesTotal": "10",
                "link": "index.native_signal_set.hpp.9ffc603fcc79fece95e8ec3db6da594d.html",
                "name": "native_signal_set.hpp"
              },
              {
                "branchesClass": "coverage-medium",
                "branchesCoverage": "78.1",
                "coverage": "98.9",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "98.9",
                "linesExec": "173",
                "linesTotal": "175",
                "link": "index.native_socket_option.hpp.a76639c5921dee2dc753160de6371063.html",
                "name": "native_socket_option.hpp"
              },
              {
                "branchesClass": "coverage-high",
                "branchesCoverage": "100.0",
                "coverage": "100.0",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "100.0",
                "linesExec": "29",
                "linesTotal": "29",
                "link": "index.native_stream_file.hpp.7a9e1daf81b4df7585ebcddfea80d27f.html",
                "name": "native_stream_file.hpp"
              },
              {
                "branchesClass": "coverage-high",
                "branchesCoverage": "100.0",
                "coverage": "96.9",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "96.9",
                "linesExec": "63",
                "linesTotal": "65",
                "link": "index.native_tcp_acceptor.hpp.ca18329a9f9124c80f59e965af1bd489.html",
                "name": "native_tcp_acceptor.hpp"
              },
              {
                "branchesClass": "coverage-high",
                "branchesCoverage": "100.0",
                "coverage": "100.0",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-low",
                "functionsCoverage": "71.4",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "100.0",
                "linesExec": "56",
                "linesTotal": "56",
                "link": "index.native_tcp_socket.hpp.5b2ee26d3e3b7fdb23392228d56d892d.html",
                "name": "native_tcp_socket.hpp"
              },
              {
                "branchesClass": "coverage-high",
                "branchesCoverage": "100.0",
                "coverage": "100.0",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "100.0",
                "linesExec": "105",
                "linesTotal": "105",
                "link": "index.native_udp_socket.hpp.27547cdde3569fb4f3e3816d76a082bf.html",
                "name": "native_udp_socket.hpp"
              },
              {
                "branchesClass": "coverage-high",
                "branchesCoverage": "100.0",
                "coverage": "100.0",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "100.0",
                "linesExec": "15",
                "linesTotal": "15",
                "link": "index.native_win_object_handle.hpp.97863a46c57b200969df4781008a2c77.html",
                "name": "native_win_object_handle.hpp"
              },
              {
                "branchesClass": "coverage-high",
                "branchesCoverage": "100.0",
                "coverage": "100.0",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "100.0",
                "linesExec": "16",
                "linesTotal": "16",
                "link": "index.native_win_random_access_handle.hpp.af6cab85c0d8c1ce12974c310cf55639.html",
                "name": "native_win_random_access_handle.hpp"
              },
              {
                "branchesClass": "coverage-high",
                "branchesCoverage": "100.0",
                "coverage": "100.0",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "100.0",
                "linesExec": "17",
                "linesTotal": "17",
                "link": "index.native_win_stream_handle.hpp.572a9d60fce2814b70e636f4a1604fe0.html",
                "name": "native_win_stream_handle.hpp"
              }
            ],
            "coverage": "96.3",
            "coverageClass": "coverage-high",
            "diff": "UNDEFINED",
            "functionsClass": "coverage-high",
            "functionsCoverage": "97.6",
            "isDirectory": true,
            "linesClass": "coverage-high",
            "linesCoverage": "96.3",
            "linesExec": "5133",
            "linesTotal": "5332",
            "link": "index.native.e74b7429d096469e4f401c37e756bd44.html",
            "name": "native"
          },
          {
            "branchesClass": "coverage-high",
            "branchesCoverage": "100.0",
            "coverage": "100.0",
            "coverageClass": "coverage-high",
            "diff": "UNDEFINED",
            "functionsClass": "coverage-low",
            "functionsCoverage": "70.0",
            "isDirectory": false,
            "linesClass": "coverage-high",
            "linesCoverage": "100.0",
            "linesExec": "11",
            "linesTotal": "11",
            "link": "index.connect.hpp.4b18fdcd064b35e8c4b9afcf705cb8f0.html",
            "name": "connect.hpp"
          },
          {
            "branchesClass": "coverage-medium",
            "branchesCoverage": "82.6",
            "coverage": "94.3",
            "coverageClass": "coverage-high",
            "diff": "UNDEFINED",
            "functionsClass": "coverage-low",
            "functionsCoverage": "74.6",
            "isDirectory": false,
            "linesClass": "coverage-high",
            "linesCoverage": "94.3",
            "linesExec": "83",
            "linesTotal": "88",
            "link": "index.delay.hpp.8335000aef4fb16378f48f7244dea0c3.html",
            "name": "delay.hpp"
          },
          {
            "branchesClass": "coverage-high",
            "branchesCoverage": "100.0",
            "coverage": "100.0",
            "coverageClass": "coverage-high",
            "diff": "UNDEFINED",
            "functionsClass": "coverage-high",
            "functionsCoverage": "100.0",
            "isDirectory": false,
            "linesClass": "coverage-high",
            "linesCoverage": "100.0",
            "linesExec": "26",
            "linesTotal": "26",
            "link": "index.endpoint.hpp.1ccb342d895a11aee228d921682dd0b4.html",
            "name": "endpoint.hpp"
          },
          {
            "branchesClass": "coverage-unknown",
            "branchesCoverage": "-",
            "coverage": "100.0",
            "coverageClass": "coverage-high",
            "diff": "UNDEFINED",
            "functionsClass": "coverage-high",
            "functionsCoverage": "100.0",
            "isDirectory": false,
            "linesClass": "coverage-high",
            "linesCoverage": "100.0",
            "linesExec": "2",
            "linesTotal": "2",
            "link": "index.error.hpp.648c7124bf7ec7ce0e86291b635d79ae.html",
            "name": "error.hpp"
          },
          {
            "branchesClass": "coverage-unknown",
            "branchesCoverage": "-",
            "coverage": "100.0",
            "coverageClass": "coverage-high",
            "diff": "UNDEFINED",
            "functionsClass": "coverage-high",
            "functionsCoverage": "100.0",
            "isDirectory": false,
            "linesClass": "coverage-high",
            "linesCoverage": "100.0",
            "linesExec": "4",
            "linesTotal": "4",
            "link": "index.file_base.hpp.a5ed66ad8445c6022f695288d06839a2.html",
            "name": "file_base.hpp"
          },
          {
            "branchesClass": "coverage-high",
            "branchesCoverage": "93.3",
            "coverage": "99.1",
            "coverageClass": "coverage-high",
            "diff": "UNDEFINED",
            "functionsClass": "coverage-high",
            "functionsCoverage": "100.0",
            "isDirectory": false,
            "linesClass": "coverage-high",
            "linesCoverage": "99.1",
            "linesExec": "107",
            "linesTotal": "108",
            "link": "index.io_context.hpp.2cea8a014e7c11575d09a9def3b8cf05.html",
            "name": "io_context.hpp"
          },
          {
            "branchesClass": "coverage-high",
            "branchesCoverage": "100.0",
            "coverage": "100.0",
            "coverageClass": "coverage-high",
            "diff": "UNDEFINED",
            "functionsClass": "coverage-high",
            "functionsCoverage": "100.0",
            "isDirectory": false,
            "linesClass": "coverage-high",
            "linesCoverage": "100.0",
            "linesExec": "42",
            "linesTotal": "42",
            "link": "index.ip_address.hpp.b82953b3cd8a7e50ce590719be736274.html",
            "name": "ip_address.hpp"
          },
          {
            "branchesClass": "coverage-high",
            "branchesCoverage": "100.0",
            "coverage": "100.0",
            "coverageClass": "coverage-high",
            "diff": "UNDEFINED",
            "functionsClass": "coverage-high",
            "functionsCoverage": "100.0",
            "isDirectory": false,
            "linesClass": "coverage-high",
            "linesCoverage": "100.0",
            "linesExec": "13",
            "linesTotal": "13",
            "link": "index.ipv4_address.hpp.1f1cc02a319c00d14efc1b9bbac380a9.html",
            "name": "ipv4_address.hpp"
          },
          {
            "branchesClass": "coverage-high",
            "branchesCoverage": "90.0",
            "coverage": "100.0",
            "coverageClass": "coverage-high",
            "diff": "UNDEFINED",
            "functionsClass": "coverage-high",
            "functionsCoverage": "100.0",
            "isDirectory": false,
            "linesClass": "coverage-high",
            "linesCoverage": "100.0",
            "linesExec": "19",
            "linesTotal": "19",
            "link": "index.ipv6_address.hpp.e700c8b05e8de3160034cb406c3490eb.html",
            "name": "ipv6_address.hpp"
          },
          {
            "branchesClass": "coverage-high",
            "branchesCoverage": "94.4",
            "coverage": "100.0",
            "coverageClass": "coverage-high",
            "diff": "UNDEFINED",
            "functionsClass": "coverage-high",
            "functionsCoverage": "100.0",
            "isDirectory": false,
            "linesClass": "coverage-high",
            "linesCoverage": "100.0",
            "linesExec": "14",
            "linesTotal": "14",
            "link": "index.local_endpoint.hpp.3e32cf6ac5a5b063f9a1ec9c09a29d89.html",
            "name": "local_endpoint.hpp"
          },
          {
            "branchesClass": "coverage-high",
            "branchesCoverage": "91.4",
            "coverage": "97.8",
            "coverageClass": "coverage-high",
            "diff": "UNDEFINED",
            "functionsClass": "coverage-high",
            "functionsCoverage": "100.0",
            "isDirectory": false,
            "linesClass": "coverage-high",
            "linesCoverage": "97.8",
            "linesExec": "89",
            "linesTotal": "91",
            "link": "index.local_stream_acceptor.hpp.fd9d9f6fda6741a3c9ae7a53ffd1e262.html",
            "name": "local_stream_acceptor.hpp"
          },
          {
            "branchesClass": "coverage-high",
            "branchesCoverage": "100.0",
            "coverage": "100.0",
            "coverageClass": "coverage-high",
            "diff": "UNDEFINED",
            "functionsClass": "coverage-high",
            "functionsCoverage": "94.7",
            "isDirectory": false,
            "linesClass": "coverage-high",
            "linesCoverage": "100.0",
            "linesExec": "54",
            "linesTotal": "54",
            "link": "index.local_stream_socket.hpp.30936fa7bd58c6f9105f5fed699402b9.html",
            "name": "local_stream_socket.hpp"
          },
          {
            "branchesClass": "coverage-high",
            "branchesCoverage": "100.0",
            "coverage": "100.0",
            "coverageClass": "coverage-high",
            "diff": "UNDEFINED",
            "functionsClass": "coverage-high",
            "functionsCoverage": "100.0",
            "isDirectory": false,
            "linesClass": "coverage-high",
            "linesCoverage": "100.0",
            "linesExec": "11",
            "linesTotal": "11",
            "link": "index.openssl_stream.hpp.a681b43f6d7c79d10fb15a94a8325fee.html",
            "name": "openssl_stream.hpp"
          },
          {
            "branchesClass": "coverage-high",
            "branchesCoverage": "100.0",
            "coverage": "100.0",
            "coverageClass": "coverage-high",
            "diff": "UNDEFINED",
            "functionsClass": "coverage-high",
            "functionsCoverage": "100.0",
            "isDirectory": false,
            "linesClass": "coverage-high",
            "linesCoverage": "100.0",
            "linesExec": "38",
            "linesTotal": "38",
            "link": "index.random_access_file.hpp.3df17c93a825f0e3f5dbe0f5580b43c1.html",
            "name": "random_access_file.hpp"
          },
          {
            "branchesClass": "coverage-medium",
            "branchesCoverage": "88.9",
            "coverage": "98.0",
            "coverageClass": "coverage-high",
            "diff": "UNDEFINED",
            "functionsClass": "coverage-high",
            "functionsCoverage": "100.0",
            "isDirectory": false,
            "linesClass": "coverage-high",
            "linesCoverage": "98.0",
            "linesExec": "99",
            "linesTotal": "101",
            "link": "index.resolver.hpp.36c23bee17a1fb182ed9a4814af15d5c.html",
            "name": "resolver.hpp"
          },
          {
            "branchesClass": "coverage-medium",
            "branchesCoverage": "77.8",
            "coverage": "96.0",
            "coverageClass": "coverage-high",
            "diff": "UNDEFINED",
            "functionsClass": "coverage-high",
            "functionsCoverage": "100.0",
            "isDirectory": false,
            "linesClass": "coverage-high",
            "linesCoverage": "96.0",
            "linesExec": "24",
            "linesTotal": "25",
            "link": "index.signal_set.hpp.b464843277cf8d1a57c243385cacb103.html",
            "name": "signal_set.hpp"
          },
          {
            "branchesClass": "coverage-high",
            "branchesCoverage": "100.0",
            "coverage": "96.1",
            "coverageClass": "coverage-high",
            "diff": "UNDEFINED",
            "functionsClass": "coverage-high",
            "functionsCoverage": "90.9",
            "isDirectory": false,
            "linesClass": "coverage-high",
            "linesCoverage": "96.1",
            "linesExec": "99",
            "linesTotal": "103",
            "link": "index.socket_option.hpp.64f94fe7e541488f95ee3c316d639895.html",
            "name": "socket_option.hpp"
          },
          {
            "branchesClass": "coverage-medium",
            "branchesCoverage": "83.3",
            "coverage": "100.0",
            "coverageClass": "coverage-high",
            "diff": "UNDEFINED",
            "functionsClass": "coverage-high",
            "functionsCoverage": "100.0",
            "isDirectory": false,
            "linesClass": "coverage-high",
            "linesCoverage": "100.0",
            "linesExec": "13",
            "linesTotal": "13",
            "link": "index.stream_file.hpp.8a55105cfad04621267e0aec1894ae5e.html",
            "name": "stream_file.hpp"
          },
          {
            "branchesClass": "coverage-medium",
            "branchesCoverage": "89.2",
            "coverage": "97.7",
            "coverageClass": "coverage-high",
            "diff": "UNDEFINED",
            "functionsClass": "coverage-high",
            "functionsCoverage": "100.0",
            "isDirectory": false,
            "linesClass": "coverage-high",
            "linesCoverage": "97.7",
            "linesExec": "86",
            "linesTotal": "88",
            "link": "index.tcp_acceptor.hpp.66aa8d0eaf61300e4447202694510faf.html",
            "name": "tcp_acceptor.hpp"
          },
          {
            "branchesClass": "coverage-medium",
            "branchesCoverage": "87.3",
            "coverage": "98.1",
            "coverageClass": "coverage-high",
            "diff": "UNDEFINED",
            "functionsClass": "coverage-high",
            "functionsCoverage": "93.3",
            "isDirectory": false,
            "linesClass": "coverage-high",
            "linesCoverage": "98.1",
            "linesExec": "202",
            "linesTotal": "206",
            "link": "index.tcp_server.hpp.fff21b793b86c6deaeace2bd6cead48c.html",
            "name": "tcp_server.hpp"
          },
          {
            "branchesClass": "coverage-medium",
            "branchesCoverage": "89.5",
            "coverage": "100.0",
            "coverageClass": "coverage-high",
            "diff": "UNDEFINED",
            "functionsClass": "coverage-high",
            "functionsCoverage": "100.0",
            "isDirectory": false,
            "linesClass": "coverage-high",
            "linesCoverage": "100.0",
            "linesExec": "51",
            "linesTotal": "51",
            "link": "index.tcp_socket.hpp.1535b36c2cf90e33da4787e6f2956c13.html",
            "name": "tcp_socket.hpp"
          },
          {
            "branchesClass": "coverage-low",
            "branchesCoverage": "56.0",
            "coverage": "100.0",
            "coverageClass": "coverage-high",
            "diff": "UNDEFINED",
            "functionsClass": "coverage-high",
            "functionsCoverage": "92.6",
            "isDirectory": false,
            "linesClass": "coverage-high",
            "linesCoverage": "100.0",
            "linesExec": "10",
            "linesTotal": "10",
            "link": "index.timeout.hpp.37ade28f74f43251c0cfbf00f394df7e.html",
            "name": "timeout.hpp"
          },
          {
            "branchesClass": "coverage-high",
            "branchesCoverage": "100.0",
            "coverage": "100.0",
            "coverageClass": "coverage-high",
            "diff": "UNDEFINED",
            "functionsClass": "coverage-high",
            "functionsCoverage": "94.9",
            "isDirectory": false,
            "linesClass": "coverage-high",
            "linesCoverage": "100.0",
            "linesExec": "26",
            "linesTotal": "26",
            "link": "index.tls_context.hpp.1d4823b6169e9f72026e1ed24ea99d14.html",
            "name": "tls_context.hpp"
          },
          {
            "branchesClass": "coverage-medium",
            "branchesCoverage": "83.3",
            "coverage": "92.9",
            "coverageClass": "coverage-high",
            "diff": "UNDEFINED",
            "functionsClass": "coverage-high",
            "functionsCoverage": "95.0",
            "isDirectory": false,
            "linesClass": "coverage-high",
            "linesCoverage": "92.9",
            "linesExec": "26",
            "linesTotal": "28",
            "link": "index.tls_stream.hpp.7b6ddf0febe61fa5e4aa9fd1fc6385e0.html",
            "name": "tls_stream.hpp"
          },
          {
            "branchesClass": "coverage-medium",
            "branchesCoverage": "82.9",
            "coverage": "100.0",
            "coverageClass": "coverage-high",
            "diff": "UNDEFINED",
            "functionsClass": "coverage-high",
            "functionsCoverage": "98.5",
            "isDirectory": false,
            "linesClass": "coverage-high",
            "linesCoverage": "100.0",
            "linesExec": "120",
            "linesTotal": "120",
            "link": "index.udp_socket.hpp.2b59f8c82adb67a9a737a891653419f8.html",
            "name": "udp_socket.hpp"
          },
          {
            "branchesClass": "coverage-unknown",
            "branchesCoverage": "-",
            "coverage": "100.0",
            "coverageClass": "coverage-high",
            "diff": "UNDEFINED",
            "functionsClass": "coverage-high",
            "functionsCoverage": "100.0",
            "isDirectory": false,
            "linesClass": "coverage-high",
            "linesCoverage": "100.0",
            "linesExec": "2",
            "linesTotal": "2",
            "link": "index.wait_traits.hpp.39139e33428c4aed4458c208cce3245e.html",
            "name": "wait_traits.hpp"
          },
          {
            "branchesClass": "coverage-high",
            "branchesCoverage": "100.0",
            "coverage": "100.0",
            "coverageClass": "coverage-high",
            "diff": "UNDEFINED",
            "functionsClass": "coverage-high",
            "functionsCoverage": "100.0",
            "isDirectory": false,
            "linesClass": "coverage-high",
            "linesCoverage": "100.0",
            "linesExec": "15",
            "linesTotal": "15",
            "link": "index.win_object_handle.hpp.f31091545d2759bf7b75ee74d1cc71dc.html",
            "name": "win_object_handle.hpp"
          },
          {
            "branchesClass": "coverage-low",
            "branchesCoverage": "70.0",
            "coverage": "94.3",
            "coverageClass": "coverage-high",
            "diff": "UNDEFINED",
            "functionsClass": "coverage-high",
            "functionsCoverage": "100.0",
            "isDirectory": false,
            "linesClass": "coverage-high",
            "linesCoverage": "94.3",
            "linesExec": "33",
            "linesTotal": "35",
            "link": "index.win_random_access_handle.hpp.41e221d1a386766f4c847e6e0e66b0d3.html",
            "name": "win_random_access_handle.hpp"
          },
          {
            "branchesClass": "coverage-medium",
            "branchesCoverage": "75.0",
            "coverage": "100.0",
            "coverageClass": "coverage-high",
            "diff": "UNDEFINED",
            "functionsClass": "coverage-high",
            "functionsCoverage": "100.0",
            "isDirectory": false,
            "linesClass": "coverage-high",
            "linesCoverage": "100.0",
            "linesExec": "5",
            "linesTotal": "5",
            "link": "index.win_stream_handle.hpp.a2f5e1d630cc87a661dd7d7fcb4c206b.html",
            "name": "win_stream_handle.hpp"
          }
        ],
        "coverage": "96.2",
        "coverageClass": "coverage-high",
        "diff": "UNDEFINED",
        "functionsClass": "coverage-high",
        "functionsCoverage": "94.9",
        "isDirectory": true,
        "linesClass": "coverage-high",
        "linesCoverage": "96.2",
        "linesExec": "7456",
        "linesTotal": "7747",
        "link": "index.corosio.80a986f30187fd40b6e98d70cf1158f5.html",
        "name": "include/boost/corosio"
      },
      {
        "branchesClass": "coverage-medium",
        "branchesCoverage": "88.0",
        "children": [
          {
            "branchesClass": "coverage-high",
            "branchesCoverage": "90.0",
            "children": [
              {
                "branchesClass": "coverage-medium",
                "branchesCoverage": "85.7",
                "children": [
                  {
                    "branchesClass": "coverage-high",
                    "branchesCoverage": "100.0",
                    "coverage": "100.0",
                    "coverageClass": "coverage-high",
                    "diff": "UNDEFINED",
                    "functionsClass": "coverage-high",
                    "functionsCoverage": "100.0",
                    "isDirectory": false,
                    "linesClass": "coverage-high",
                    "linesCoverage": "100.0",
                    "linesExec": "8",
                    "linesTotal": "8",
                    "link": "index.except.cpp.77a1476dac0550a2caab85549a41315b.html",
                    "name": "except.cpp"
                  },
                  {
                    "branchesClass": "coverage-medium",
                    "branchesCoverage": "83.3",
                    "coverage": "93.8",
                    "coverageClass": "coverage-high",
                    "diff": "UNDEFINED",
                    "functionsClass": "coverage-high",
                    "functionsCoverage": "100.0",
                    "isDirectory": false,
                    "linesClass": "coverage-high",
                    "linesCoverage": "93.8",
                    "linesExec": "15",
                    "linesTotal": "16",
                    "link": "index.open_listener.hpp.6d8c7c2fb881009f4a8b2957b287b243.html",
                    "name": "open_listener.hpp"
                  },
                  {
                    "branchesClass": "coverage-medium",
                    "branchesCoverage": "75.0",
                    "coverage": "83.3",
                    "coverageClass": "coverage-medium",
                    "diff": "UNDEFINED",
                    "functionsClass": "coverage-high",
                    "functionsCoverage": "100.0",
                    "isDirectory": false,
                    "linesClass": "coverage-medium",
                    "linesCoverage": "83.3",
                    "linesExec": "5",
                    "linesTotal": "6",
                    "link": "index.use_backend_service.hpp.f598e87bd23a36c39e6018987a0c0955.html",
                    "name": "use_backend_service.hpp"
                  }
                ],
                "coverage": "93.3",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": true,
                "linesClass": "coverage-high",
                "linesCoverage": "93.3",
                "linesExec": "28",
                "linesTotal": "30",
                "link": "index.detail.758c5aa379d7ea00350e6e791d3f6c49.html",
                "name": "detail"
              },
              {
                "branchesClass": "coverage-medium",
                "branchesCoverage": "89.0",
                "children": [
                  {
                    "branchesClass": "coverage-medium",
                    "branchesCoverage": "87.6",
                    "children": [
                      {
                        "branchesClass": "coverage-medium",
                        "branchesCoverage": "83.3",
                        "coverage": "100.0",
                        "coverageClass": "coverage-high",
                        "diff": "UNDEFINED",
                        "functionsClass": "coverage-high",
                        "functionsCoverage": "100.0",
                        "isDirectory": false,
                        "linesClass": "coverage-high",
                        "linesCoverage": "100.0",
                        "linesExec": "34",
                        "linesTotal": "34",
                        "link": "index.context_impl.hpp.2858910a506ed277b6b9e302946818fa.html",
                        "name": "context_impl.hpp"
                      },
                      {
                        "branchesClass": "coverage-high",
                        "branchesCoverage": "90.7",
                        "coverage": "97.4",
                        "coverageClass": "coverage-high",
                        "diff": "UNDEFINED",
                        "functionsClass": "coverage-high",
                        "functionsCoverage": "100.0",
                        "isDirectory": false,
                        "linesClass": "coverage-high",
                        "linesCoverage": "97.4",
                        "linesExec": "111",
                        "linesTotal": "114",
                        "link": "index.engine_driver.hpp.24c12f6f786de828ed2b6ff94a23a4b3.html",
                        "name": "engine_driver.hpp"
                      },
                      {
                        "branchesClass": "coverage-medium",
                        "branchesCoverage": "85.3",
                        "coverage": "94.4",
                        "coverageClass": "coverage-high",
                        "diff": "UNDEFINED",
                        "functionsClass": "coverage-high",
                        "functionsCoverage": "100.0",
                        "isDirectory": false,
                        "linesClass": "coverage-high",
                        "linesCoverage": "94.4",
                        "linesExec": "17",
                        "linesTotal": "18",
                        "link": "index.engine_types.hpp.1aa91f8989a4266cd23370abfff0205a.html",
                        "name": "engine_types.hpp"
                      }
                    ],
                    "coverage": "97.6",
                    "coverageClass": "coverage-high",
                    "diff": "UNDEFINED",
                    "functionsClass": "coverage-high",
                    "functionsCoverage": "100.0",
                    "isDirectory": true,
                    "linesClass": "coverage-high",
                    "linesCoverage": "97.6",
                    "linesExec": "162",
                    "linesTotal": "166",
                    "link": "index.detail.a75181c0d392868bc7ab0517310bfc8e.html",
                    "name": "detail"
                  },
                  {
                    "branchesClass": "coverage-high",
                    "branchesCoverage": "90.8",
                    "coverage": "97.0",
                    "coverageClass": "coverage-high",
                    "diff": "UNDEFINED",
                    "functionsClass": "coverage-high",
                    "functionsCoverage": "100.0",
                    "isDirectory": false,
                    "linesClass": "coverage-high",
                    "linesCoverage": "97.0",
                    "linesExec": "128",
                    "linesTotal": "132",
                    "link": "index.context.cpp.31fb1279dd54bff360808a88d3d0ae7b.html",
                    "name": "context.cpp"
                  }
                ],
                "coverage": "97.3",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": true,
                "linesClass": "coverage-high",
                "linesCoverage": "97.3",
                "linesExec": "290",
                "linesTotal": "298",
                "link": "index.tls.7a4bd820adff7e41e3194f5686531851.html",
                "name": "tls"
              },
              {
                "branchesClass": "coverage-high",
                "branchesCoverage": "92.1",
                "coverage": "96.4",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "96.4",
                "linesExec": "80",
                "linesTotal": "83",
                "link": "index.endpoint.cpp.cea18beb4a7708484ea5a7a87894850a.html",
                "name": "endpoint.cpp"
              },
              {
                "branchesClass": "coverage-low",
                "branchesCoverage": "50.0",
                "coverage": "85.7",
                "coverageClass": "coverage-medium",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-medium",
                "linesCoverage": "85.7",
                "linesExec": "6",
                "linesTotal": "7",
                "link": "index.error.cpp.a0c6879c4381be501c2a44a87b091864.html",
                "name": "error.cpp"
              },
              {
                "branchesClass": "coverage-high",
                "branchesCoverage": "92.3",
                "coverage": "95.7",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "95.7",
                "linesExec": "22",
                "linesTotal": "23",
                "link": "index.host_name.cpp.0d80e42f635aac358a1138f7384d39b6.html",
                "name": "host_name.cpp"
              },
              {
                "branchesClass": "coverage-low",
                "branchesCoverage": "50.0",
                "coverage": "94.7",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "93.3",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "94.7",
                "linesExec": "54",
                "linesTotal": "57",
                "link": "index.io_context.cpp.307c2f8fee259a7dded1659580a4cec6.html",
                "name": "io_context.cpp"
              },
              {
                "branchesClass": "coverage-high",
                "branchesCoverage": "100.0",
                "coverage": "100.0",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "100.0",
                "linesExec": "14",
                "linesTotal": "14",
                "link": "index.ip_address.cpp.44d74c0cd93415f5cbae0d275da77cf6.html",
                "name": "ip_address.cpp"
              },
              {
                "branchesClass": "coverage-high",
                "branchesCoverage": "93.1",
                "coverage": "100.0",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "100.0",
                "linesExec": "99",
                "linesTotal": "99",
                "link": "index.ipv4_address.cpp.6bdd2c749cd246cd38b3b0eb3d410abc.html",
                "name": "ipv4_address.cpp"
              },
              {
                "branchesClass": "coverage-high",
                "branchesCoverage": "94.1",
                "coverage": "100.0",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "100.0",
                "linesExec": "281",
                "linesTotal": "281",
                "link": "index.ipv6_address.cpp.5456b7100ae193e1f7bb54707b36bc99.html",
                "name": "ipv6_address.cpp"
              },
              {
                "branchesClass": "coverage-medium",
                "branchesCoverage": "78.7",
                "coverage": "80.2",
                "coverageClass": "coverage-medium",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-medium",
                "linesCoverage": "80.2",
                "linesExec": "138",
                "linesTotal": "172",
                "link": "index.local_connect_pair.cpp.7328ccdb02621baacf87e122b82ce7c0.html",
                "name": "local_connect_pair.cpp"
              },
              {
                "branchesClass": "coverage-high",
                "branchesCoverage": "100.0",
                "coverage": "100.0",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "100.0",
                "linesExec": "18",
                "linesTotal": "18",
                "link": "index.local_endpoint.cpp.b56d93a22274b47be6ebb99942813e0a.html",
                "name": "local_endpoint.cpp"
              },
              {
                "branchesClass": "coverage-high",
                "branchesCoverage": "92.9",
                "coverage": "100.0",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "100.0",
                "linesExec": "87",
                "linesTotal": "87",
                "link": "index.local_stream_acceptor.cpp.a055710320d1b6565922b720c227c1e1.html",
                "name": "local_stream_acceptor.cpp"
              },
              {
                "branchesClass": "coverage-high",
                "branchesCoverage": "95.8",
                "coverage": "98.3",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "98.3",
                "linesExec": "59",
                "linesTotal": "60",
                "link": "index.local_stream_socket.cpp.0038a8e5d6a4ed2a9a559a28308163e4.html",
                "name": "local_stream_socket.cpp"
              },
              {
                "branchesClass": "coverage-high",
                "branchesCoverage": "100.0",
                "coverage": "100.0",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "100.0",
                "linesExec": "49",
                "linesTotal": "49",
                "link": "index.random_access_file.cpp.d8164d9f3b098b50611eb93c737d7c25.html",
                "name": "random_access_file.cpp"
              },
              {
                "branchesClass": "coverage-medium",
                "branchesCoverage": "75.0",
                "coverage": "100.0",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "100.0",
                "linesExec": "8",
                "linesTotal": "8",
                "link": "index.resolver.cpp.33a7fb069201cf9836b5ff5ff5ca4f5a.html",
                "name": "resolver.cpp"
              },
              {
                "branchesClass": "coverage-medium",
                "branchesCoverage": "75.0",
                "coverage": "100.0",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "100.0",
                "linesExec": "23",
                "linesTotal": "23",
                "link": "index.signal_set.cpp.c4a13883c8d71b90dd9eded9f634242c.html",
                "name": "signal_set.cpp"
              },
              {
                "branchesClass": "coverage-high",
                "branchesCoverage": "100.0",
                "coverage": "97.2",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "95.6",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "97.2",
                "linesExec": "137",
                "linesTotal": "141",
                "link": "index.socket_option.cpp.17b4922b361e28ebde4956f9f4707b9b.html",
                "name": "socket_option.cpp"
              },
              {
                "branchesClass": "coverage-high",
                "branchesCoverage": "100.0",
                "coverage": "100.0",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "100.0",
                "linesExec": "53",
                "linesTotal": "53",
                "link": "index.stream_file.cpp.b9ae75873a844b6cc2204d2b931dc281.html",
                "name": "stream_file.cpp"
              },
              {
                "branchesClass": "coverage-high",
                "branchesCoverage": "100.0",
                "coverage": "100.0",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "100.0",
                "linesExec": "71",
                "linesTotal": "71",
                "link": "index.tcp_acceptor.cpp.43d36599e2a378101559cfcb4948b753.html",
                "name": "tcp_acceptor.cpp"
              },
              {
                "branchesClass": "coverage-medium",
                "branchesCoverage": "85.2",
                "coverage": "96.6",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "96.6",
                "linesExec": "115",
                "linesTotal": "119",
                "link": "index.tcp_server.cpp.ce89588d51f0455c50ba8264c578e5c0.html",
                "name": "tcp_server.cpp"
              },
              {
                "branchesClass": "coverage-high",
                "branchesCoverage": "100.0",
                "coverage": "100.0",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "100.0",
                "linesExec": "59",
                "linesTotal": "59",
                "link": "index.tcp_socket.cpp.d57ea6bceb5cfd285dfc8522fa1cd86e.html",
                "name": "tcp_socket.cpp"
              },
              {
                "branchesClass": "coverage-medium",
                "branchesCoverage": "83.3",
                "coverage": "87.0",
                "coverageClass": "coverage-medium",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-medium",
                "linesCoverage": "87.0",
                "linesExec": "60",
                "linesTotal": "69",
                "link": "index.timer.cpp.0f02a151f6c13471bf5fdcf3706ae581.html",
                "name": "timer.cpp"
              },
              {
                "branchesClass": "coverage-high",
                "branchesCoverage": "100.0",
                "coverage": "100.0",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "100.0",
                "linesExec": "58",
                "linesTotal": "58",
                "link": "index.udp_socket.cpp.d574386ae9422ff336a82e4db65a3f2b.html",
                "name": "udp_socket.cpp"
              },
              {
                "branchesClass": "coverage-medium",
                "branchesCoverage": "83.3",
                "coverage": "93.1",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "93.1",
                "linesExec": "27",
                "linesTotal": "29",
                "link": "index.win_object_handle.cpp.09c7981ede24e813a98d97b20269c47c.html",
                "name": "win_object_handle.cpp"
              },
              {
                "branchesClass": "coverage-medium",
                "branchesCoverage": "83.3",
                "coverage": "93.1",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "93.1",
                "linesExec": "27",
                "linesTotal": "29",
                "link": "index.win_random_access_handle.cpp.d9462b34806ee77266ec4d946b547496.html",
                "name": "win_random_access_handle.cpp"
              },
              {
                "branchesClass": "coverage-medium",
                "branchesCoverage": "83.3",
                "coverage": "93.1",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "93.1",
                "linesExec": "27",
                "linesTotal": "29",
                "link": "index.win_stream_handle.cpp.77828e247c5d3b4e9346a9f5dab0cd59.html",
                "name": "win_stream_handle.cpp"
              }
            ],
            "coverage": "96.1",
            "coverageClass": "coverage-high",
            "diff": "UNDEFINED",
            "functionsClass": "coverage-high",
            "functionsCoverage": "99.2",
            "isDirectory": true,
            "linesClass": "coverage-high",
            "linesCoverage": "96.1",
            "linesExec": "1890",
            "linesTotal": "1966",
            "link": "index.src.672d30821758d9af2eb9d7f9b26f6833.html",
            "name": "corosio/src"
          },
          {
            "branchesClass": "coverage-medium",
            "branchesCoverage": "84.5",
            "children": [
              {
                "branchesClass": "coverage-medium",
                "branchesCoverage": "85.0",
                "children": [
                  {
                    "branchesClass": "coverage-medium",
                    "branchesCoverage": "85.0",
                    "coverage": "92.4",
                    "coverageClass": "coverage-high",
                    "diff": "UNDEFINED",
                    "functionsClass": "coverage-high",
                    "functionsCoverage": "100.0",
                    "isDirectory": false,
                    "linesClass": "coverage-high",
                    "linesCoverage": "92.4",
                    "linesExec": "425",
                    "linesTotal": "460",
                    "link": "index.engine.cpp.21a1e4c528bdd554a49b3776e522128d.html",
                    "name": "engine.cpp"
                  },
                  {
                    "branchesClass": "coverage-unknown",
                    "branchesCoverage": "-",
                    "coverage": "100.0",
                    "coverageClass": "coverage-high",
                    "diff": "UNDEFINED",
                    "functionsClass": "coverage-high",
                    "functionsCoverage": "100.0",
                    "isDirectory": false,
                    "linesClass": "coverage-high",
                    "linesCoverage": "100.0",
                    "linesExec": "3",
                    "linesTotal": "3",
                    "link": "index.engine.hpp.c280cea60debd6a7fe52aa14bc1262bd.html",
                    "name": "engine.hpp"
                  }
                ],
                "coverage": "92.4",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": true,
                "linesClass": "coverage-high",
                "linesCoverage": "92.4",
                "linesExec": "428",
                "linesTotal": "463",
                "link": "index.detail.d490c5ae7a844ea86f1917020eb3f0c1.html",
                "name": "detail"
              },
              {
                "branchesClass": "coverage-low",
                "branchesCoverage": "70.6",
                "coverage": "100.0",
                "coverageClass": "coverage-high",
                "diff": "UNDEFINED",
                "functionsClass": "coverage-high",
                "functionsCoverage": "100.0",
                "isDirectory": false,
                "linesClass": "coverage-high",
                "linesCoverage": "100.0",
                "linesExec": "45",
                "linesTotal": "45",
                "link": "index.openssl_stream.cpp.6da1fcbbf43740376788c7eac26aae4b.html",
                "name": "openssl_stream.cpp"
              }
            ],
            "coverage": "93.1",
            "coverageClass": "coverage-high",
            "diff": "UNDEFINED",
            "functionsClass": "coverage-high",
            "functionsCoverage": "100.0",
            "isDirectory": true,
            "linesClass": "coverage-high",
            "linesCoverage": "93.1",
            "linesExec": "473",
            "linesTotal": "508",
            "link": "index.src.2fcc51e9c85f7a0676afbd74b8cf3c04.html",
            "name": "openssl/src"
          }
        ],
        "coverage": "95.5",
        "coverageClass": "coverage-high",
        "diff": "UNDEFINED",
        "functionsClass": "coverage-high",
        "functionsCoverage": "99.3",
        "isDirectory": true,
        "linesClass": "coverage-high",
        "linesCoverage": "95.5",
        "linesExec": "2363",
        "linesTotal": "2474",
        "link": "index.src.25d902c24283ab8cfbac54dfa101ad31.html",
        "name": "src"
      }
    ],
    "coverage": "96.1",
    "coverageClass": "coverage-high",
    "diff": "UNDEFINED",
    "functionsClass": "coverage-high",
    "functionsCoverage": "95.5",
    "isDirectory": true,
    "linesClass": "coverage-high",
    "linesCoverage": "96.1",
    "linesExec": "9819",
    "linesTotal": "10221",
    "link": "index.html",
    "name": "D:/a/corosio/corosio"
  }
];
