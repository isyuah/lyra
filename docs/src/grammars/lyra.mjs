// Complete TextMate grammar for Lyra code blocks on the documentation site.
// Mirrors editors/vscode/syntaxes/lyra.tmLanguage.json; keep both in sync.
// Shiki uses the lower-case language id so ```lyra fences resolve to it.
import grammar from "./lyra.tmLanguage.json";

export default { ...grammar, name: "lyra" };
