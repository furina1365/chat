export function conversationIdFromUrl() {
  return /^\/c\/(\d+)$/.exec(location.pathname)?.[1]
    || /^#conversation-(\d+)$/.exec(location.hash)?.[1] || null;
}

export function updateConversationUrl(id: string | null, replace = false) {
  const path = id ? `/c/${id}` : '/';
  if (`${location.pathname}${location.search}${location.hash}` === path) return;
  if (replace) history.replaceState(null, '', path);
  else history.pushState(null, '', path);
}
