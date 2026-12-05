/* Take a member out of a scene's text before it is parsed.
 *
 * A scene carries "sources" and "actions": where each value comes from and
 * what each action does, which are the server's business. The renderer keeps
 * the whole document as a tree, and on a chip without PSRAM those two members
 * are RAM the page itself could use. So a board short of RAM drops them from
 * the text first. No parsing: the text is walked once and closed up in place.
 */
#pragma once

/* Remove the top-level member `name` (and its comma) from the JSON object in
 * `json`, in place. Text that is not an object, or has no such member, is
 * left as it is. */
void scene_trim_member(char *json, const char *name);
