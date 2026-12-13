export type ItemKind = 'file' | 'text';
export type ShareAccess = 'public' | 'owner';
export interface LibraryItem {
  id: string;
  kind: ItemKind;
  name: string;
  size: number;
  expires_at?: number | null;
  access_override?: ShareAccess | null;
}
export interface LibraryList {
  items: LibraryItem[];
  next_before: string | null;
  used_bytes: number;
  quota_bytes: number;
  max_file_bytes: number;
  max_text_bytes: number;
  server_now?: number;
  default_access?: ShareAccess;
  retention_seconds?: number;
}
export interface LibraryShare {
  token: string;
  expires_at: number;
  server_now?: number;
  share_base_url?: string | null;
  lan_origins?: string[];
  access: ShareAccess;
}
