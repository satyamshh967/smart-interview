import unittest

from nlp_engine import NLPEvaluator

GOOD = (
    "First I clarify the input and the constraints. My approach is to iterate over the array once and store each "
    "number in a hash map, so I can check whether the complement was already seen. The brute force version compares "
    "every pair, which is O(n^2). With the hash map the time complexity is O(n) and the space complexity is O(n). "
    "An edge case is an empty array or duplicate values, where we return an empty list."
)


class NLPEvaluatorTest(unittest.TestCase):
    def test_empty_transcript_scores_zero(self):
        for text in ("", "   \n"):
            result = NLPEvaluator.evaluate(text)
            self.assertEqual(result["overallScore"], 0)
            self.assertEqual(result["wordCount"], 0)

    def test_structured_answer_beats_a_vague_one(self):
        good = NLPEvaluator.evaluate(GOOD)
        vague = NLPEvaluator.evaluate("um I guess I would like, you know, just try something and maybe it works")
        self.assertGreater(good["overallScore"], vague["overallScore"] + 30)
        self.assertGreater(vague["fillerCount"], 2)

    def test_detects_terms_and_complexity(self):
        result = NLPEvaluator.evaluate(GOOD)
        self.assertIn("hash map", result["detectedKeywords"])
        self.assertIn("brute force", result["detectedKeywords"])
        self.assertTrue(result["complexityIdentified"])
        self.assertEqual(result["complexityAwarenessScore"], 100)

    def test_terms_match_whole_words_only(self):
        result = NLPEvaluator.evaluate("I was heaping praise on the street")
        self.assertEqual(result["detectedKeywords"], [])

    def test_scores_stay_in_range(self):
        for text in ("a", "um " * 200, GOOD * 20):
            result = NLPEvaluator.evaluate(text)
            for key, value in result.items():
                if key.endswith("Score"):
                    self.assertTrue(0 <= value <= 100, f"{key}={value}")


if __name__ == "__main__":
    unittest.main()
