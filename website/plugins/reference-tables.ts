import type {Root, TableCell} from 'mdast';

function value(cell: TableCell) {
  return cell.children.map((part) => ('value' in part ? part.value : '')).join('');
}

// Preserve a single Markdown table for GitHub, agents and the website.
// Narrow layouts reuse the column labels instead of squeezing long SQL names.
export default function referenceTables() {
  return (tree: Root) => {
    for (const table of tree.children) {
      if (table.type !== 'table') continue;
      const [head, ...rows] = table.children;
      const labels = head.children.map(value);
      const settings = labels.join() === 'Setting,Type,Description';
      if (labels.length < 3 || !['Function', 'Provider', 'Setting'].includes(labels[0])) continue;

      table.data = {...table.data, hProperties: {'data-reference': 'true', role: 'table'}};
      for (const row of rows) {
        const id = settings ? value(row.children[0]) : undefined;
        row.data = {...row.data, hProperties: {role: 'row', ...(id && {id})}};
        row.children.forEach((cell, index) => {
          cell.data = {...cell.data, hProperties: {role: 'cell', 'data-column': labels[index]}};
        });
      }
    }
  };
}
