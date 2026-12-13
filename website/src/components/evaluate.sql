SELECT actual, expected,
  ai_eval_score(
    actual, expected, 'normalized'
  ) AS passed
FROM (VALUES
  ('Billing', 'billing'),
  ('support', 'billing')
) t(actual, expected);
