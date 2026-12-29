// Reads preview rows including the editable new-name input values.
export async function readPreviewRows(page) {
  return page.locator(".preview-row:not(.is-head)").evaluateAll((rows) =>
    rows.map((row) => {
      const oldText = row.querySelector(".p-old")?.textContent?.trim() ?? "";
      const input = row.querySelector(".p-new input");
      const newText = input ? input.value : row.querySelector(".p-new")?.textContent?.trim() ?? "";
      const reason = row.querySelector(".p-reason")?.textContent?.trim() ?? "";
      const status = row.querySelector(".p-status")?.textContent?.trim() ?? "";
      return `${oldText} ${newText} ${reason} ${status}`.replace(/\s+/g, " ").trim();
    }),
  );
}
